#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

// How many pictures are shown for each drawn one when nobody has set a number (docs/STEREO_PLAN.md, "Frame generation in 3D"). It is asked once for each
// frame that generated pictures are made for. Times are microseconds of one clock. Nothing of Direct3D or the game is in here: tools/lab/auto-test runs it alone.
//
// The rule is Origins' (docs/FRAME_GENERATION.md, `count=auto`): up when the game can't reach target / multiplier, by more than 10 %, for two windows of a second;
// down when there are 15 % to spare at the next lower one, for three; and a way down that is taken back within 6 s closes the way down for 10 s, twice as
// long each time, up to 60. Other than there:
//   - both ways go straight to the number that fits. From 2x, a game with 35 frames a second needs 5x on a display with 165 Hz: not four steps of 2 s. And after
//     a slow load a menu isn't held at 27 frames a second and let go step by step. Up, the better of the two seconds counts: a load or a cutscene that is
//     just getting faster needs less. Down, only as far as the card's time is known; else by one.
//   - a window counts by its usual frames. A single long one changes nothing, and Origins' rule for hitches (below 60 % of the cap) would have kept that game at 2x for good.
//   - what the game could do is told by the card's time too: Reflex also waits when the card is the slower one, and that isn't time to spare.
namespace anvil12::eyes::generate {
class Automatic {
 public:
  struct Frame {
    int64_t now{};
    double waited{};  // since the last one: how long we held the game
    double slept{};   // and how long Reflex did. The two can overlap, on two threads
    double busy{};    // how long the card needed for the newest frame that this is known of; 0: not known
  };
  void configure(unsigned low, unsigned high) {
    high = std::max(high, 2u), low = std::clamp(low, 2u, high);
    if (low == low_ && high == high_) return;
    low_ = low, high_ = high, count_ = std::clamp(count_ ? count_ : low, low, high);
    pause();
  }
  unsigned count() const { return count_; }
  void pause() { start_ = last_ = 0, clear(), up_ = down_ = 0; }  // nothing is generated: what was seen before doesn't count
  double reached() const { return reached_; }                    // frames a second in the last window, and those that would have been possible
  double possible() const { return possible_; }
  // `hz`: the pictures a second to reach; 0: not known, and all stays as it is. True: count() is another one now.
  bool frame(const Frame& f, double hz) {
    if (last_ && f.now - last_ > 1000000) pause();
    if (!last_) return last_ = start_ = f.now, false;
    const double took = double(f.now - last_);
    last_ = f.now;
    if (f.now < start_) return false;  // right after a change
    all_.push_back(std::max(took - f.waited, 1.)), own_.push_back(std::max(took - std::max(f.waited, f.slept), 1.));
    if (f.busy > 0) busy_.push_back(f.busy);
    if (f.now - start_ < 1000000 || all_.size() < 5) return false;
    reached_ = 1e6 / usual(all_);
    const bool known = busy_.size() * 2 >= all_.size();
    possible_ = 1e6 / std::max(usual(own_), known ? usual(busy_) : 0.);
    clear(), start_ = f.now;
    if (hz <= 0 || low_ == high_ || reached_ < 12) return up_ = down_ = 0, false;  // so few aren't a game that runs: it loads
    const auto short_of = [&](unsigned n) { return reached_ < .9 * hz / n; };
    const auto enough_for = [&](unsigned n) { return .85 * possible_ >= hz / n; };
    unsigned fits = count_;
    while (fits < high_ && short_of(fits)) ++fits;
    if (fits > count_) up_to_ = up_ ? std::min(up_to_, fits) : fits, ++up_;
    else up_ = 0;
    fits = count_;
    while (f.now >= closed_ && fits > low_ && enough_for(fits - 1) && (known || fits == count_)) --fits;
    if (fits < count_) down_to_ = down_ ? std::max(down_to_, fits) : fits, ++down_;
    else down_ = 0;
    if (dropped_ && f.now - dropped_ > 20000000) closing_ = 10, dropped_ = 0;  // that one was right
    if (up_ >= 2) {
      count_ = up_to_;
      if (dropped_ && f.now - dropped_ < 6000000) closed_ = f.now + closing_ * 1000000, closing_ = std::min<int64_t>(closing_ * 2, 60), dropped_ = 0;
    } else if (down_ >= 3) {
      count_ = down_to_, dropped_ = f.now;
    } else {
      return false;
    }
    up_ = down_ = 0, start_ = f.now + 300000;
    return true;
  }

 private:
  // The mean without the few that took far longer than the middle one.
  static double usual(std::vector<double>& v) {
    const auto middle = v.begin() + std::ptrdiff_t(v.size() / 2);
    std::nth_element(v.begin(), middle, v.end());
    const double most = 2.5 * *middle;
    double sum = 0, n = 0;
    for (const double x : v)
      if (x <= most) sum += x, ++n;
    return sum / n;
  }
  void clear() { all_.clear(), own_.clear(), busy_.clear(); }

  unsigned low_{}, high_{}, count_{}, up_{}, down_{}, up_to_{}, down_to_{};
  int64_t start_{}, last_{}, dropped_{}, closed_{}, closing_{10};
  double reached_{}, possible_{};
  std::vector<double> all_, own_, busy_;
};
}  // namespace anvil12::eyes::generate
