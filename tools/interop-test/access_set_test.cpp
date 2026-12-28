// src/stereo/access_set.h against the plain list of accesses it replaced, and the time each takes on the
// render thread. src/fg/queue_drain.h: when it leaves out a frame.
//   g++ -std=gnu++20 -O2 -Isrc tools/interop-test/access_set_test.cpp -o /tmp/access_set_test && /tmp/access_set_test
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include "fg/queue_drain.h"
#include "stereo/access_set.h"

using namespace aco;
struct Access { const void* res; bool write; };
using List = std::vector<Access>;
static double ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void check(bool ok, const char* what) {
  if (!ok) { printf("FAILED: %s\n", what); exit(1); }
}

int main() {
  std::mt19937 rng(7);
  double old_ms = 0, new_ms = 0;
  for (int round = 0; round < 200; ++round) {
    // A frame of command lists, executed in order. The last round has the size of the world's frames.
    const bool big = round == 199;
    const size_t lists = big ? 40 : 1 + rng() % 12, per = big ? 65000 : rng() % 400, pool = big ? 4000 : 1 + rng() % 600;
    std::vector<List> in(lists);
    std::vector<AccessSet> sets(lists);
    for (size_t i = 0; i < lists; ++i)
      for (size_t k = 0; k < per; ++k) {
        const Access a{reinterpret_cast<const void*>((1 + rng() % pool) * 64), rng() % 5 == 0};
        in[i].push_back(a);
        sets[i].add(a.res, a.write);
      }
    double t = ms();
    List frame;
    for (const List& l : in) frame.insert(frame.end(), l.begin(), l.end());
    std::unordered_map<const void*, bool> first;
    std::unordered_set<const void*> written;
    for (const Access& a : frame) {
      first.emplace(a.res, a.write);
      if (a.write) written.insert(a.res);
    }
    old_ms = ms() - t;
    t = ms();
    AccessSet all;
    for (const AccessSet& s : sets) all.append(s);
    size_t n = 0, w = 0;
    all.each([&](const AccessSet::Entry& e) { ++n, w += e.written; });
    new_ms = ms() - t;
    check(n == first.size() && n == all.size() && w == written.size(), "counts");
    all.each([&](const AccessSet::Entry& e) {
      check(first.at(e.res) == e.first_write && written.count(e.res) == size_t(e.written), "first access / written");
    });
  }
  printf("access set: same result as the list in 200 frames; end of a frame with 2.6 million accesses: %.1f ms before, %.2f ms now\n",
         old_ms, new_ms);

  // Presents held back all the time (a display slower than its reported rate): ever rarer attempts.
  QueueDrain d;
  int64_t now = 1;
  int left_out = 0;
  for (; now < 600000000; now += 22222) left_out += d.update(now, 3500);
  check(left_out >= 7 && left_out <= 9, "back-off while leaving out frames doesn't help");
  // Free Presents, or only some blocked: nothing. After 30 s free it starts over.
  for (const int64_t end = now + 40000000; now < end; now += 22222) check(!d.update(now, 20), "free");
  check(d.hold == QueueDrain::kFirstHold, "hold starts over");
  for (int i = 0; i < 400; ++i, now += 22222) check(!d.update(now, i % 20 ? 3500 : 20), "not steady");
  for (left_out = 0; !left_out; now += 22222) left_out += d.update(now, 3500);
  printf("queue drain: 8 +- 1 frames left out in 10 minutes that stay blocked, none while Presents are free\n");
}
