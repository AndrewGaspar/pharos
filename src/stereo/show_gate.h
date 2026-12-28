#pragma once
// When the game's window shows two eyes side by side (half width each) and when it shows the game's own flat picture.
// A half side-by-side picture is right only while the compositor splits this window: on a flat display, in a window it
// doesn't split or one the game has misplaced, it's a squeezed picture twice. The compositor splits it while the
// window has the stereo tag, so flat = no tag and the game's frame untouched, at full resolution.
// No Windows here: tools/interop-test/show_gate_test.cpp runs it.
#include <algorithm>
#include <cstring>

#include "core/shown_display.h"

namespace aco {

inline constexpr Flat kWaiting{"waiting for the display", "not-ready"};
inline constexpr Flat kSettling{"waiting for the display to settle", "not-ready"};
inline constexpr Flat kNoPair{"waiting for the game's first 3D picture", "not-ready"};
inline constexpr Flat kAsking{"waiting for the display to split the window", "not-ready"};
inline constexpr Flat kElsewhere{"not on a 3D display", "not-ready"};
inline constexpr Flat kNotSplit{"the display doesn't split this window", "not-split", "The display shows this window as it is, not one half to each eye."};

// What Quiver is told: its notice comes at once, and a game changes its display mode and size a few times while it
// starts, so a reason with words counts only once it has lasted. The wrong monitor is news only to someone who
// started the game for 3D or has seen it in 3D (`expected`), not to one who leaves 3D on and plays on a 2D monitor.
class FlatNotice {
 public:
  static constexpr double kLasts = 5;  // seconds

  const Flat* step(const Flat* why, bool expected, double now) {
    if (why != why_) why_ = why, since_ = now;
    if (why && !expected && !strcmp(why->code, "wrong-monitor")) return &kElsewhere;
    return why && why->text && now - since_ < kLasts ? &kSettling : why;
  }

 private:
  const Flat* why_ = nullptr;
  double since_ = 0;
};

class ShowGate {
 public:
  static constexpr double kAnswer = 2;     // seconds to wait for the compositor's first answer
  static constexpr double kSplit = 3;      // for it to split a window we tagged
  static constexpr double kFault = 1;      // a fault shorter than this doesn't end 3D
  static constexpr double kSoon = .5;      // the window has to be right for this long before 3D starts
  static constexpr double kSettle = 3;     // and for this long, doubled each time, before it comes back
  static constexpr int kFrames = 15;       // complete frames in a row before 3D starts

  enum class State { flat, asking, pair };

  // `fault`: why this window can't be shown right (null = it can). `whole`: the last frame can be drawn for two eyes.
  // Returns the state for the frame about to be shown.
  State step(const Shown& at, const Flat* fault, bool whole, double now) {
    if (!began_) began_ = true, start_ = now, clear_ = now - kSoon;
    if (at.panel != Shown::Panel::unknown) answered_ = true;
    if (at.panel == Shown::Panel::unknown) {
      if (answered_) return state_;  // a missed answer changes nothing
      if (at.asked && now - start_ < kAnswer) return set(State::flat, &kWaiting, now);
    }
    // Not a compositor that splits windows: the player's word that this display is in 3D is all there is.
    if (at.panel == Shown::Panel::unknown || !at.tags) return set(State::pair, nullptr, now);
    if (at.panel == Shown::Panel::flat) fault = &kNot3D;
    if (refused_ && at.panel == refused_by_) fault = &kNotSplit;
    else refused_ = false;
    if (fault) {
      clear_ = -1;
      if (state_ != State::pair) return set(State::flat, fault, now);
      if (bad_ < 0) bad_ = now;
      if (now - bad_ < kFault) return state_;
      settle_ = std::clamp(settle_ * 2, kSettle, 48.);
      return set(State::flat, fault, now);
    }
    bad_ = -1;
    if (clear_ < 0) clear_ = now;
    if (state_ == State::pair) {
      if (at.split) unsplit_ = -1;
      else if (unsplit_ < 0) unsplit_ = now;
      else if (now - unsplit_ > kFault) return refuse(at, now);
      return state_;
    }
    frames_ = whole ? frames_ + 1 : 0;
    if (state_ == State::flat) {
      if (now - clear_ < settle_) return set(State::flat, &kSettling, now);
      if (frames_ < kFrames) return set(State::flat, &kNoPair, now);
      return set(State::asking, &kAsking, now);
    }
    if (at.split && whole) return set(State::pair, nullptr, now);
    if (now - since_ > kSplit && !at.split) return refuse(at, now);
    return state_;
  }
  void reset() { *this = {}; }

  State state() const { return state_; }
  bool tagged() const { return state_ != State::flat; }
  // Whether frames are worth recording: not while only another display or place would help.
  bool wants_frames() const { return state_ != State::flat || clear_ >= 0; }
  const Flat* why() const { return why_; }  // null in 3D

 private:
  State set(State s, const Flat* why, double now) {
    if (s != state_) since_ = now, unsplit_ = bad_ = -1;
    if (s == State::flat && state_ != State::flat) frames_ = 0;
    state_ = s;
    why_ = why;
    return s;
  }
  State refuse(const Shown& at, double now) {
    refused_ = true;
    refused_by_ = at.panel;
    clear_ = -1;
    return set(State::flat, &kNotSplit, now);
  }
  State state_ = State::flat;
  const Flat* why_ = nullptr;
  bool began_ = false, answered_ = false, refused_ = false;
  Shown::Panel refused_by_ = Shown::Panel::unknown;
  int frames_ = 0;
  double start_ = 0, since_ = 0, clear_ = 0, bad_ = -1, unsplit_ = -1, settle_ = kSoon;
};

}  // namespace aco
