// How long the automatic multiplier waits after a step down that was in vain (src/fg/step_down.h). tools/lab/step-down-test builds and runs it on this machine.
#include <cstdio>
#include <vector>

#include "fg/step_down.h"

int main() {
  constexpr int64_t s = 1000000;
  int failed = 0;
  const auto expect = [&](const char* what, const std::vector<int64_t>& got, const std::vector<int64_t>& wanted) {
    printf("%s:", what);
    for (const auto x : got) printf(" %lld", static_cast<long long>(x));
    if (got != wanted) {
      printf("  FAILED, wanted");
      for (const auto x : wanted) printf(" %lld", static_cast<long long>(x));
      failed = 1;
    }
    puts(" s");
  };
  // Windows of 1 s, as in both users. Down after three windows with the way open, up two windows later, each time in vain.
  const auto run = [&](aco::StepDown& way, int64_t& now, int steps) {
    std::vector<int64_t> waited;
    int64_t since = 0;
    int open = 0, low = 0;
    while (int(waited.size()) < steps) {
      now += s;
      if (low) {
        if (++low == 3) way.up(now), low = 0, since = now;
      } else {
        open = way.open(now) ? open + 1 : 0;
        if (open == 1 && since) waited.push_back((now - since) / s);
        if (open == 3) way.down(now), open = 0, low = 1;
      }
      way.window(now);
    }
    return waited;
  };
  aco::StepDown way;
  int64_t now = 100 * s;
  expect("closed after each step down in vain", run(way, now, 6), {10, 20, 40, 60, 60, 60});
  // This one holds for 20 s: the next in vain begins at 10 again.
  way.down(now);
  for (int i = 0; i < 25; ++i) way.window(now += s);
  way.up(now);
  expect("after one that held", {way.open(now)}, {1});
  expect("and then", run(way, now, 2), {10, 20});
  puts(failed ? "FAILED" : "PASSED");
  return failed;
}
