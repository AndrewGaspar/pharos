// Offline check of the eye page reader and the hold: g++ -std=c++20 -O2 -Wall -Isrc
// tools/interop-test/eye_page_test.cpp -o build/eye_page_test -pthread && build/eye_page_test
#include "xr/eye_page.h"

#include <atomic>
#include <cstdio>
#include <thread>

using namespace aco;
static int failed = 0;
static void check(const char* what, bool ok) {
  if (!ok) ++failed, printf("FAILED: %s\n", what);
}
static void publish(xr::EyePage& p, float x, uint32_t flags) {
  const uint32_t s = __atomic_load_n(&p.sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&p.sequence, s + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  p.flags = flags;
  for (int i = 0; i < 3; ++i) p.left[i] = p.right[i] = i == 2 ? 1 + x : x;
  p.right[0] += .06f;
  __atomic_store_n(&p.sequence, s + 2, __ATOMIC_RELEASE);
}

int main() {
  static xr::EyePage page{};
  xr::EyePage got;
  check("no page before the magic", xr::read_eye_page(&page, got) == xr::EyePageRead::no_page);
  page.version = 1;
  page.magic = xr::kEyePageMagic;
  publish(page, .1f, 1);
  head::Eyes e;
  check("a sample", xr::read_eye_page(&page, got) == xr::EyePageRead::ok && xr::eyes_of(got, e) && e.tracking && e.left.x == .1f);
  page.sequence |= 1;
  check("busy while the writer is inside", xr::read_eye_page(&page, got) == xr::EyePageRead::busy);
  page.sequence &= ~1u;
  page.version = 2;
  check("another version", xr::read_eye_page(&page, got) == xr::EyePageRead::no_page);
  page.version = 1;
  publish(page, NAN, 1);
  check("not a number", xr::read_eye_page(&page, got) == xr::EyePageRead::ok && !xr::eyes_of(got, e));

  const float nobody[3] = {0, .1f, .6f};
  std::memcpy(page.left, nobody, sizeof(nobody));
  std::memcpy(page.right, nobody, sizeof(nobody));
  check("both eyes in one place", xr::read_eye_page(&page, got) == xr::EyePageRead::ok && !xr::eyes_of(got, e));

  // a writer as fast as it can be: no sample may mix two
  std::atomic<bool> stop{false};
  publish(page, 0, 1);
  std::thread writer([&] { for (int i = 0; !stop; ++i) publish(page, float(i % 1000) / 1000, 1); });
  int good = 0, torn = 0;
  for (int i = 0; i < 3000000; ++i)
    if (xr::read_eye_page(&page, got) == xr::EyePageRead::ok) {
      ++good;
      torn += got.left[0] != got.right[1] || got.left[2] != 1 + got.left[0] || got.right[2] != got.left[2];
    }
  stop = true;
  writer.join();
  check("samples while the writer runs", good > 1000);
  check("none torn", torn == 0);

  // tracking lost, found, and the source gone: never a jump, and it gets there
  const head::Eyes rest{{-.03f, 0, .6f}, {.03f, 0, .6f}, false};
  xr::EyeHold hold;
  float last = -.03f, step = 0;
  auto run = [&](double from, double to, const head::Eyes* live) {
    head::Eyes s;
    for (double t = from; t < to; t += .01) {
      s = hold.step(live, rest, t);
      step = std::max(step, std::fabs(s.left.x - last));
      last = s.left.x;
    }
    return s;
  };
  head::Eyes right{{.17f, .1f, .7f}, {.23f, .1f, .7f}, true}, lost = right, left = right;
  lost.tracking = false;
  lost.left.x = .5f;  // whatever a lost tracker says
  left.left.x = -.23f, left.right.x = -.17f;
  check("reaches the viewer", run(0, 1, &right).left.x == .17f);
  const auto held = run(1, 2, &lost);
  check("lost: held", held.left.x == .17f && !held.tracking);
  check("found elsewhere: reaches it", run(2, 3, &left).left.x == -.23f);
  check("source silent: held at first", run(3, 5.5, nullptr).left.x == -.23f);
  check("source gone: back to the nominal viewer", run(5.5, 7, nullptr).left.x == -.03f);
  check("no jump", step < .02f);
  printf("%s (%d samples while written, largest step in 10 ms %.1f mm)\n", failed ? "FAILED" : "ok", good, step * 1000);
  return failed;
}
