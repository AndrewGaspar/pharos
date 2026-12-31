#pragma once
// The viewer's eyes as hypxr-eyes publishes them (HypXRland, tools/displayxr/eyes/EyePage.h): one shared
// page, one writer, any number of readers, no locks. No Windows here: checked offline by
// tools/interop-test/eye_page_test.cpp.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "head/window.h"

namespace aco::xr {

// Metres from the panel's centre, +X right, +Y up, +Z toward the viewer.
struct EyePage {
  uint32_t magic, version;
  uint32_t sequence;  // odd while the writer is inside
  uint32_t flags;     // 1 = a viewer is seen now; clear = the last known position
  int64_t target_ns;  // CLOCK_MONOTONIC, when the viewer is there
  float left[3], right[3];
  char source[64];
};
static_assert(sizeof(EyePage) == 112);
constexpr uint32_t kEyePageMagic = 0x53455948, kEyePageVersion = 1, kEyePageTracking = 1;

enum class EyePageRead { ok, busy, no_page };

inline EyePageRead read_eye_page(const EyePage* page, EyePage& out) {
  for (int tries = 0; tries < 64; ++tries) {
    if (__atomic_load_n(&page->magic, __ATOMIC_ACQUIRE) != kEyePageMagic ||
        __atomic_load_n(&page->version, __ATOMIC_RELAXED) != kEyePageVersion)
      return EyePageRead::no_page;
    const uint32_t before = __atomic_load_n(&page->sequence, __ATOMIC_ACQUIRE);
    if (before & 1) continue;
    std::memcpy(&out, page, sizeof(out));
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&page->sequence, __ATOMIC_RELAXED) == before) return EyePageRead::ok;
  }
  return EyePageRead::busy;
}

// False for a position no viewer has.
inline bool eye_at(const float* e, head::Vec3& out) {
  if (!std::isfinite(e[0]) || !std::isfinite(e[1]) || !std::isfinite(e[2]) || std::fabs(e[0]) > 10 ||
      std::fabs(e[1]) > 10 || e[2] < .05f || e[2] > 10)
    return false;
  out = {e[0], e[1], e[2]};
  return true;
}
inline float apart(const head::Vec3& a, const head::Vec3& b) { return std::hypot(b.x - a.x, b.y - a.y, b.z - a.z); }
// Nor eyes in one place: LeiaSR reports both at (0, 0.1, 0.6), as tracked, without the display's camera (the display is asleep).
inline bool both_eyes(const float* left, const float* right, head::Eyes& out, float least = .02f) {
  return eye_at(left, out.left) && eye_at(right, out.right) && apart(out.left, out.right) > least;
}
// Eyes much too close together still have a good midpoint, and EyeDistance gives them their distance back.
inline bool eyes_of(const EyePage& page, head::Eyes& out) {
  out.tracking = page.flags & kEyePageTracking;
  return both_eyes(page.left, page.right, out, .001f);
}

// What the picture is drawn for while tracking comes and goes. Lost: the last position is held. Found again:
// the picture eases over to the live position. No source for a while: it eases back to the nominal viewer.
class EyeHold {
 public:
  static constexpr double kEase = .4, kGone = 3;  // seconds

  // `live` null = the source gave nothing. `now` in seconds, never decreasing.
  head::Eyes step(const head::Eyes* live, const head::Eyes& rest, double now) {
    if (!started_) {
      started_ = true;
      shown_ = rest;
      heard_ = now;
    }
    if (live) heard_ = now;
    const State want = live && live->tracking ? Live : now - heard_ > kGone ? Rest : Held;
    if (want != state_) {
      state_ = want;
      from_ = shown_;
      since_ = now;
    }
    if (state_ != Held) {
      const float t = float(std::min((now - since_) / kEase, 1.)), k = t * t * (3 - 2 * t);
      const head::Eyes& to = state_ == Live ? *live : rest;
      shown_.left = mix(from_.left, to.left, k);
      shown_.right = mix(from_.right, to.right, k);
    }
    shown_.tracking = state_ == Live;
    return shown_;
  }

 private:
  enum State { Held, Live, Rest };
  static head::Vec3 mix(const head::Vec3& a, const head::Vec3& b, float k) {
    return k >= 1 ? b : head::Vec3{a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k};
  }
  head::Eyes shown_, from_;
  State state_ = Held;
  bool started_ = false;
  double heard_ = 0, since_ = 0;
};

// "I sit here": the middle of the eyes over half a second in which the viewer is seen all the time, and not while the
// picture still eases over to them.
class SeatFinder {
 public:
  static constexpr double kLook = .5, kGiveUp = 5;  // seconds
  static constexpr int kLeast = 10;                 // pictures
  enum Result { nothing, found, gave_up };

  void ask() { asked_ = true, begun_ = -1; }
  void cancel() { asked_ = false; }
  // Every picture, asked or not.
  Result step(const head::Eyes& eyes, double now) {
    if (!eyes.tracking) seen_ = now, n_ = 0;
    if (!asked_) return nothing;
    if (begun_ < 0) begun_ = now, n_ = 0;
    if (eyes.tracking && now - seen_ >= EyeHold::kEase) {
      if (!n_) from_ = now, sum_ = {};
      sum_ = {sum_.x + (eyes.left.x + eyes.right.x) / 2, sum_.y + (eyes.left.y + eyes.right.y) / 2, sum_.z + (eyes.left.z + eyes.right.z) / 2};
      ++n_;
      if (now - from_ >= kLook && n_ >= kLeast) return asked_ = false, found;
    }
    if (now - begun_ > kGiveUp) return asked_ = false, gave_up;
    return nothing;
  }
  head::Vec3 seat() const { return {sum_.x / n_, sum_.y / n_, sum_.z / n_}; }

 private:
  bool asked_ = false;
  double begun_ = -1, seen_ = -1e9, from_ = 0;
  int n_ = 0;
  head::Vec3 sum_;
};

// The viewer's own distance between the eyes, for a camera tracker. Its distance wanders by several mm and falls to
// 30 mm and less for seconds, still marked as tracked; it does so around the point midway between the eyes, which stays
// good (docs/HEAD_WINDOW.md). So that point passes through as it is, without lag, and only the distance is replaced:
// by a slow median of the plausible ones, from the nominal viewer's on.
class EyeDistance {
 public:
  static constexpr float kLeast = .054f, kMost = .074f, kPace = .0001f;  // metres; metres a second

  // `shown` is what the picture would be drawn for, `live` as in EyeHold.
  head::Eyes step(head::Eyes shown, const head::Eyes* live, const head::Eyes& rest, double now) {
    if (!(distance_ > 0)) distance_ = std::clamp(apart(rest.left, rest.right), kLeast, kMost), last_ = now;
    const float pace = kPace * float(std::clamp(now - last_, 0., .1));
    last_ = now;
    if (live && live->tracking)
      if (const float seen = apart(live->left, live->right); seen > kLeast && seen < kMost)
        distance_ += std::clamp(seen - distance_, -pace, pace);
    const head::Vec3 l = shown.left, r = shown.right, mid{(l.x + r.x) / 2, (l.y + r.y) / 2, (l.z + r.z) / 2};
    // Eyes this close have no direction worth keeping, and only their distance is drawn (head/window.h).
    const float was = apart(l, r), k = distance_ / 2 / was;
    const head::Vec3 half = was > .001f ? head::Vec3{(r.x - l.x) * k, (r.y - l.y) * k, (r.z - l.z) * k} : head::Vec3{distance_ / 2, 0, 0};
    shown.left = {mid.x - half.x, mid.y - half.y, mid.z - half.z};
    shown.right = {mid.x + half.x, mid.y + half.y, mid.z + half.z};
    return shown;
  }

 private:
  float distance_ = 0;
  double last_ = 0;
};
}  // namespace aco::xr
