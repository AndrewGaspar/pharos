// The automatic multiplier of frame generation in 3D (src/ports/anvil12_eyes_auto.h) against made-up games. Nothing of Direct3D: tools/lab/auto-test builds and runs it here.
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "ports/anvil12_eyes_auto.h"

using anvil12::eyes::generate::Automatic;
namespace {
struct Load { double processor, card; };  // milliseconds of a frame's work, the card's without generated pictures
struct Game {
  std::function<Load(double)> at;  // seconds
  double hz = 165;
  unsigned low = 2, high = 6;
  double seconds = 60;
  bool reflex = true, timed = true;  // Reflex waits, not we; the card's time is known
  double pair = 1.8;                 // ms for each generated pair
};
struct Change { double at; unsigned to; };
struct Result { std::vector<Change> changes; unsigned last{}; double shown{}; };  // shown: pictures a second in the last 10 s
Result play(const Game& g) {
  Automatic a;
  a.configure(g.low, g.high);
  std::mt19937 dice(7);
  std::normal_distribution<double> noise(0, .04);
  Result r;
  double now = 1, pictures = 0;
  a.frame({int64_t(now * 1e6)}, g.hz);
  while (now < 1 + g.seconds) {
    const Load l = g.at(now - 1);
    const unsigned n = a.count();
    const double processor = l.processor * (1 + noise(dice)), card = (l.card + g.pair * (n - 1)) * (1 + noise(dice)), limit = g.hz > 0 ? 1000 * n / g.hz * (g.reflex ? 1.005 : 1) : 0;
    const double took = std::max({processor, card, limit}), spare = took - processor;
    now += took / 1000;
    if (now > g.seconds - 9) pictures += n;
    // Reflex waits for the card as well. Our own wait is only there for the display.
    const double slept = g.reflex ? spare : 0, waited = g.reflex ? 0 : std::max(0., limit - std::max(processor, card));
    if (a.frame({int64_t(now * 1e6), waited * 1000, slept * 1000, g.timed ? card * 1000 : 0}, g.hz)) r.changes.push_back({now - 1, a.count()});
  }
  return r.last = a.count(), r.shown = pictures / 10, r;
}
int failed;
Result expect(const char* name, const Game& g, unsigned last, size_t most) {
  const auto r = play(g);
  std::string all;
  for (const auto& c : r.changes) all += " " + std::to_string(int(std::lround(c.at))) + "s:" + std::to_string(c.to) + "x";
  const bool ok = r.last == last && r.changes.size() <= most;
  printf("%s: %ux at the end, %zu changes (%s ), %.0f pictures a second%s\n", name, r.last, r.changes.size(), all.c_str(), r.shown, ok ? "" : ": FAILED");
  if (!ok) printf("  wanted %ux and at most %zu changes\n", last, most), failed = 1;
  return r;
}
}  // namespace
int main() {
  const auto steady = [](double processor, double card) { return [=](double) { return Load{processor, card}; }; };
  // The display that this is for: 165 Hz. In the game's world it draws 30 to 40 frames, in its menus 60.
  // More pictures cost the card time, so a second step can follow the first.
  if (expect("35 a second, the card is slower", {steady(12, 23)}, 5, 2).changes.back().at > 6) printf("  FAILED: it takes too long\n"), failed = 1;
  expect("35 a second, the processor is slower", {steady(28.5, 12)}, 5, 1);
  expect("28 a second", {steady(12, 28)}, 6, 2);
  expect("41 a second", {steady(24.4, 15)}, 4, 1);
  expect("60 a second", {steady(12, 14)}, 3, 1);
  expect("120 a second", {steady(6, 5)}, 2, 0);
  expect("20 a second: the most there is", {steady(50, 20)}, 6, 1);
  expect("no more than 4x allowed", {steady(12, 23), 165, 2, 4}, 4, 1);
  expect("one number allowed", {steady(12, 23), 165, 3, 3}, 3, 0);
  expect("the display's rate isn't known", {steady(12, 23), 0}, 2, 0);
  expect("a display with 240 Hz", {steady(12, 23), 240}, 6, 1);
  expect("a display with 60 Hz", {steady(12, 23), 60}, 2, 0);
  // From the world into a menu and back.
  const auto menu = [](double s) { return s < 20 || s > 50 ? Load{12, 23} : Load{8, 9}; };
  for (const bool reflex : {true, false}) {
    const auto r = expect(reflex ? "a menu for 30 s, Reflex waits" : "a menu for 30 s, we wait", {menu, 165, 2, 6, 80, reflex}, 5, 6);
    bool lower = false;
    for (const auto& c : r.changes) lower |= c.at > 20 && c.at < 35 && c.to <= 3;
    if (!lower) printf("  FAILED: in the menu it doesn't come down to 3x\n"), failed = 1;
  }
  // It mustn't go to and fro. At every speed, also right where one number gives way to another.
  size_t worst = 0;
  double at = 0;
  for (double ms = 8; ms < 45; ms += .25)
    for (const bool card : {true, false}) {
      const auto r = play({card ? steady(ms / 2, ms) : steady(ms, ms / 2), 165, 2, 6, 120});
      if (r.changes.size() > worst) worst = r.changes.size(), at = card ? -ms : ms;
    }
  printf("steady games of 8 to 45 ms a frame: at most %zu changes in 120 s (at %.2f ms, %s is slower)%s\n", worst, std::abs(at), at < 0 ? "the card" : "the processor", worst > 2 ? ": FAILED" : "");
  failed |= worst > 2;
  // A scene that turns: 32 to 48 frames a second, every 8 s. Changes are free, but not a dozen a minute.
  const auto turning = [](double s) { return Load{12, 1000 / (40 + 8 * std::sin(s * 2 * 3.14159 / 8)) - 7}; };
  expect("a scene that gets lighter and heavier every 8 s", {turning, 165, 2, 6, 120}, play({turning, 165, 2, 6, 120}).last, 6);
  // A long frame now and then, and a load.
  const auto hitches = [n = 0](double) mutable { return Load{++n % 40 ? 14. : 400., 13}; };
  expect("a frame of 400 ms every 40", {hitches}, 3, 1);
  const auto loads = [](double s) { return s > 20 && s < 30 ? Load{300, 5} : Load{12, 23}; };
  expect("10 s of loading at 3 a second", {loads}, 5, 2);
  // As it was in the game: 60 in menus, 22 to 34 in the world. A slow start of a load or a cutscene, whenever it comes within a second, changes nothing.
  for (double from = 20; from < 21; from += .1) {
    const auto start = [=](double s) { return s > from && s < from + 1 ? Load{12, 60} : Load{8, 9}; };
    if (const auto r = play({start, 165, 2, 6, 40}); r.changes.size() > 1) printf("  FAILED: a slow second at %.1f s changes the number %zu times\n", from, r.changes.size()), failed = 1;
  }
  // A load of 5 s with 20 a second between two menus: up once, and back in two steps at most: making more pictures costs the card time that counts as the game's. In the menu nobody wants 27 frames a second for long.
  const auto between = [](double s) { return s > 20 && s < 25 ? Load{45, 10} : Load{8, 9}; };
  if (const auto r = expect("a slow load of 5 s between two menus", {between, 165, 2, 6, 60}, 3, 3); r.changes.back().at > 33) printf("  FAILED: it takes too long to come back\n"), failed = 1;
  const auto world = [](double s) { return s < 5 ? Load{8, 9} : Load{12, 1000 / (28 + 6 * std::sin(s * 2 * 3.14159 / 25)) - 8}; };
  expect("a menu, then 22 to 34 a second in the world", {world, 165, 2, 6, 120}, play({world, 165, 2, 6, 120}).last, 11);
  // Reflex waits for a card that is slower: that isn't time to spare. Without the card's time nobody could tell, and it would come down in vain: then it has to become rare.
  const Game blind{steady(12, 23), 165, 2, 6, 300, true, false};
  expect("the card is slower, its time isn't known", blind, play(blind).last, 16);
  puts(failed ? "FAILED" : "PASSED");
  return failed;
}
