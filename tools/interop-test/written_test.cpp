// g++ -std=c++20 -Isrc tools/interop-test/written_test.cpp -o build/written_test && build/written_test
// Two contexts and pooled constant buffers, as in Origins' main menu: whose contents an effect's shader gets.
#include "stereo/written.h"

#include <cstdio>
using namespace aco;
static int bad = 0;
static void check(const char* what, bool ok) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}
static uint64_t writes = 0;
static Written block(float first, uint64_t list) {
  Written w;
  w.data.resize(8192);
  std::memcpy(w.data.data(), &first, sizeof(first));
  w.valid = true, w.at = ++writes, w.list = list;
  return w;
}
static Written tiles(int cubemaps, uint64_t list) {
  Written w = block(0, list);
  std::memcpy(w.data.data(), &cubemaps, sizeof(cubemaps));
  return w;
}
int main() {
  bool stale;
  int count;
  // Frame 1: context A writes the capsules (a float first) into the buffer. Frame 2: context B writes the light tiles into it,
  // and A binds it to the light tiles' shader.
  const Written own = block(.0021f, 7), any = tiles(3, 4);
  check("the old way (own copy first) loops a thousand million times", !loop_count_fits(own.data.data(), 8192, 0, 21, &count) && count > 900000000);
  const Written* got = latest(&own, &any, 8, &stale);
  check("another context wrote it since: that one, and it says so", got == &any && stale);
  check("its count fits", got && loop_count_fits(got->data.data(), 8192, 0, 21, &count) && count == 3);
  check("written in this command list: its own, whatever another list did meanwhile", latest(&own, &any, 7, &stale) == &own && !stale);
  const Written later = tiles(5, 9);
  check("own and newest, from an earlier list", latest(&later, &later, 12, &stale) == &later && !stale);
  check("never written here", latest(nullptr, &any, 1, &stale) == &any && !stale);
  Written lost = any;
  lost.valid = false, lost.at = ++writes;
  check("written since in a way we don't follow: not known", !latest(&own, &lost, 8, &stale) && stale);
  Written mine = own;
  mine.valid = false;
  check("the same in this list: not known", !latest(&mine, &any, 7, &stale));
  check("nothing known", !latest(nullptr, nullptr, 1, &stale));
  check("a block too short for the count", !loop_count_fits(own.data.data(), 100, 4608, 16, &count));
  std::puts(bad ? "FAILED" : "PASSED");
  return bad != 0;
}
