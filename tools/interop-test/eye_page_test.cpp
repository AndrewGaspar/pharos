// Offline check of the eye page reader, the hold and the steady eye distance: g++ -std=c++20 -O2 -Wall -Isrc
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

  auto pair = [&](float apart) {
    page.left[0] = -apart / 2, page.right[0] = apart / 2;
    return xr::read_eye_page(&page, got) == xr::EyePageRead::ok && xr::eyes_of(got, e);
  };
  check("a collapsed pair still has its midpoint", pair(.005f) && !pair(.0005f));
  check("OpenXR's eyes: not below 20 mm", pair(.019f) && !xr::both_eyes(page.left, page.right, e) && pair(.021f) && xr::both_eyes(page.left, page.right, e));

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

  // A made-up tracker as page_eyes sees it: the head sways and turns, the distance wanders around 67 mm, falls to
  // 28 and then 1.5 mm for 10 s while still tracked, in any direction, and tracking is gone for the 7 s after that
  // (the page repeats its last eyes).
  const head::Eyes nominal{{-.0315f, 0, .6f}, {.0315f, 0, .6f}, false};
  auto middle = [](const head::Eyes& s) { return head::Vec3{(s.left.x + s.right.x) / 2, (s.left.y + s.right.y) / 2, (s.left.z + s.right.z) / 2}; };
  xr::EyeHold eased;
  xr::EyeDistance steady;
  head::Eyes seen;
  float off = 0, change = 0, least = 1, most = 0, before = .063f, learned = 0, after_fall = 0;
  for (int i = 0; i < 120 * 90; ++i) {
    const double t = i / 120.;
    const bool fallen = t >= 60 && t < 70, gone = t >= 70 && t < 77;
    if (!gone) {
      const float apart = fallen ? t < 65 ? .028f : .0015f : .067f + .004f * float(std::sin(t * 9)) + .002f * float(std::sin(t * 47));
      const float turn = fallen ? float(i * 2) : .6f * float(std::sin(t * .7)), x = .15f * float(std::sin(t * 2)), z = .6f + .05f * float(std::sin(t));
      const float hx = apart / 2 * std::cos(turn), hz = apart / 2 * std::sin(turn);
      seen = {{x - hx, .1f, z - hz}, {x + hx, .1f, z + hz}, true};
    }
    seen.tracking = !gone;
    const head::Eyes in = eased.step(&seen, nominal, t), s = steady.step(in, &seen, nominal, t);
    const float d = xr::apart(s.left, s.right);
    off = std::max(off, xr::apart(middle(in), middle(s)));
    change = std::max(change, std::fabs(d - before));
    least = std::min(least, d), most = std::max(most, d), before = d;
    if (t < 60) learned = d;
    if (t < 77) after_fall = d;
  }
  check("steady: the point between the eyes passes through", off < 1e-6f);
  check("steady: starts at the nominal distance and moves to the viewer's", least > .0629f && learned > .065f && most < .068f);
  check("steady: a fallen distance teaches nothing", std::fabs(after_fall - learned) < 1e-6f);
  check("steady: no visible change of distance", change < 5e-6f);
  xr::EyeDistance wide;
  const head::Eyes far{{-.05f, 0, .6f}, {.05f, 0, .6f}, true}, together{{.1f, 0, .6f}, {.1f, 0, .6f}, true};
  head::Eyes s = wide.step(far, &far, far, 0);
  check("steady: a human distance", std::fabs(xr::apart(s.left, s.right) - .074f) < 1e-6f);
  s = wide.step(together, nullptr, nominal, 1);
  check("steady: eyes that meet while easing", std::fabs(s.right.x - .137f) < 1e-6f && std::fabs(s.left.x - .063f) < 1e-6f);
  // "I sit here", at 90 pictures a second: (where the viewer sat on 30 December, swaying by 1 cm).
  {
    using Seat = xr::SeatFinder;
    auto look = [](Seat& f, double from, double to, auto tracked, double* when) {
      for (double t = from; t < to; t += 1 / 90.) {
        const float x = .16f + .01f * float(std::sin(t * 6.283 * 2));
        const Seat::Result r = f.step({{x - .032f, .045f, .75f}, {x + .032f, .055f, .79f}, tracked(t)}, t);
        if (r != Seat::nothing) return *when = t, r;
      }
      return Seat::nothing;
    };
    double when = 0;
    Seat f;
    check("seat: nothing unasked", look(f, 0, 2, [](double) { return true; }, &when) == Seat::nothing);
    f.ask();
    check("seat: found in half a second", look(f, 2, 9, [](double) { return true; }, &when) == Seat::found && when < 2.55);
    check("seat: the mean place", std::fabs(f.seat().x - .16f) < .002f && std::fabs(f.seat().y - .05f) < 1e-5f && std::fabs(f.seat().z - .77f) < 1e-5f);
    check("seat: once", look(f, 9, 12, [](double) { return true; }, &when) == Seat::nothing);
    f.ask();
    check("seat: lost in between, it starts again", look(f, 20, 30, [](double t) { return t < 20.3 || t > 21; }, &when) == Seat::found && when > 21.8);
    f.ask();
    check("seat: gives up", look(f, 40, 60, [](double t) { return std::fmod(t, .8) < .7; }, &when) == Seat::gave_up && when > 44.9 && when < 45.1);
    f.ask();
    check("seat: nobody there", look(f, 70, 80, [](double) { return false; }, &when) == Seat::gave_up);
  }
  printf("%s (%d samples while written, largest step in 10 ms %.1f mm)\n", failed ? "FAILED" : "ok", good, step * 1000);
  return failed;
}
