// When 3D starts and stops on a display (src/stereo/show_gate.h). Native:
//   g++ -std=c++20 -I src tools/interop-test/show_gate_test.cpp -o /tmp/show_gate_test && /tmp/show_gate_test
#include "stereo/show_gate.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

using namespace aco;
using State = ShowGate::State;
using Panel = Shown::Panel;

static int failed = 0;
static void check(const char* what, bool ok) {
  printf("%s %s\n", ok ? "ok    " : "FAILED", what);
  failed += !ok;
}

struct Run {
  ShowGate gate;
  Shown at;
  const char* fault = nullptr;
  bool whole = true;
  double now = 0;
  int changes = 0;
  bool splits = true;  // the compositor answers a tag, one frame later
  State step() {
    const State was = gate.state();
    gate.step(at, fault, whole, now);
    now += 1. / 100;
    changes += gate.state() != was;
    at.split = at.tags && splits && gate.tagged();
    return gate.state();
  }
  State run(double seconds) {
    for (const double end = now + seconds; now < end;) step();
    return gate.state();
  }
  bool says(const char* s) const { return gate.why() && strstr(gate.why(), s); }
};
static Run on(Panel p, bool tags = true) {
  Run r;
  r.at.panel = p;
  r.at.asked = true;
  r.at.tags = tags;
  r.at.width = 3840, r.at.height = 2160;
  return r;
}

int main() {
  {
    Run r = on(Panel::switching);
    r.whole = false;
    check("logos: flat, no tag", r.run(20) == State::flat && !r.gate.tagged() && r.gate.wants_frames());
    r.whole = true;
    check("not at the first complete frame", r.step() == State::flat);
    bool split_first = true;
    while (r.gate.state() != State::pair && r.now < 30) {
      const bool split = r.at.split;
      if (r.step() == State::pair) split_first = split;
    }
    check("3D within half a second of them, once the window is split", r.now < 20.5 && split_first && !r.gate.why());
    r.whole = false;
    check("a loading screen keeps the tag", r.run(60) == State::pair && r.changes == 2);
  }
  {
    Run r = on(Panel::flat);
    check("a flat monitor: flat, says why, records nothing", r.run(5) == State::flat && r.says("3D display") && !r.gate.wants_frames() && r.changes == 0);
    r.at.panel = Panel::switching;
    check("moved to the 3D one", r.run(4) == State::pair);
    r.at.panel = Panel::flat;
    check("moved off it: stays a moment", r.run(.5) == State::pair);
    check("then flat", r.run(1) == State::flat && !r.gate.tagged());
  }
  {
    Run r = on(Panel::switching);
    r.fault = "misplaced";
    check("a misplaced window: flat, says why", r.run(5) == State::flat && r.says("misplaced"));
    r.fault = nullptr;
    r.run(2);
    check("put right: 3D", r.gate.state() == State::pair);
    for (int i = 0; i < 200; ++i) r.fault = i % 2 ? "misplaced" : nullptr, r.run(.3);
    check("a fault that comes and goes changes nothing", r.changes == 2);
    r.changes = 0;
    for (int i = 0; i < 40; ++i) r.fault = i % 2 ? "misplaced" : nullptr, r.run(4);
    printf("       %d changes in 160 s of a fault every other 4 s\n", r.changes);
    check("no toggling back and forth", r.changes <= 4);
  }
  {
    Run r = on(Panel::switching);
    r.splits = false;
    check("the tag isn't obeyed: flat again, for good", r.run(60) == State::flat && !r.gate.tagged() && r.changes == 2 && r.says("split"));
  }
  {
    Run r = on(Panel::switching);
    r.run(2);
    r.at.panel = Panel::unknown;
    check("a missed answer changes nothing", r.run(30) == State::pair);
  }
  {
    Run r = on(Panel::unknown, false);
    r.at.asked = false;
    check("nobody to ask: a pair at once", r.step() == State::pair);
    Run d = on(Panel::unknown, false);
    check("asked, no answer: flat first", d.run(1.5) == State::flat);
    check("then as told", d.run(1) == State::pair);
    Run h = on(Panel::flat, false);
    check("a compositor without stereo windows: as told", h.step() == State::pair);
  }
  {
    // {the game's monitor, its mode, the client area, covers}, the picture, {the surface on the 3840x2160 monitor}
    const auto says = [](GameWindow g, int w, int h, int x, int y, int sw, int sh) {
      Shown at = on(Panel::switching).at;
      at.place = 1, at.places = 2;
      at.surface_x = x, at.surface_y = y, at.surface_w = sw, at.surface_h = sh;
      const char* f = place_fault(g, w, h, at);
      return std::string(f ? f : "");
    };
    const GameWindow wide{5120, 1440, 0, 2, 1920, 1080, 1920, 1080, true}, own{3840, 2160, 1, 2, 1920, 1080, 1920, 1080, true};
    const GameWindow twin{3840, 2160, 0, 2, 1920, 1080, 1920, 1080, true}, window{3840, 2160, 1, 2, 3840, 2160, 1920, 1080, false};
    check("fills it", says(own, 1920, 1080, 0, 0, 3840, 2160).empty());
    check("one logical pixel off", says(own, 1920, 1080, 0, 0, 3839, 2162).empty());
    check("the trial: the surface fills it, the picture is laid out for the other monitor", says(wide, 1920, 1080, 0, 0, 3840, 2160).find("another monitor") != std::string::npos);
    check("the same with monitors of one size", says(twin, 1920, 1080, 0, 0, 3840, 2160).find("another monitor") != std::string::npos);
    check("the monitors don't count the same: not compared", says({3840, 2160, 0, 1, 1920, 1080, 1920, 1080, true}, 1920, 1080, 0, 0, 3840, 2160).empty());
    check("monitors of one size, the surface a strip", says({3840, 2160, 1, 2, 1920, 1080, 1281, 2160, false}, 1920, 1080, 1280, 0, 1281, 2160).find("shape") != std::string::npos);
    check("monitors of one size, the surface not enlarged", says(own, 1920, 1080, 0, 0, 1920, 1080).find("fill") != std::string::npos);
    check("monitors of one size, the surface elsewhere", says(own, 1920, 1080, -5120, 0, 3840, 2160).find("outside") != std::string::npos);
    check("a window on purpose", says(window, 1920, 1080, 600, 300, 1920, 1080).empty());
    check("partly off the monitor", says(window, 1920, 1080, 3000, 300, 1920, 1080).find("outside") != std::string::npos);
    check("eight pixels off", says(own, 1920, 1080, 8, 60, 3840, 2160).empty());
    GameWindow full = twin;
    full.mode_w = full.client_w = 3840, full.mode_h = full.client_h = 2160;
    check("the other monitor of the same size, picture pixel for pixel", says(full, 3840, 2160, 0, 0, 3840, 2160).empty());
    check("the same beside its place", !says(full, 3840, 2160, 1280, 0, 3840, 2160).empty());
    check("4:3 has bars at the sides", says({3840, 2160, 1, 2, 1600, 1200, 1600, 1200, true}, 1600, 1200, 0, 0, 3840, 2160).find("narrower") != std::string::npos);
    check("21:9 has them above and below", says({3840, 2160, 1, 2, 2560, 1080, 2560, 1080, true}, 2560, 1080, 0, 0, 3840, 2160).empty());
    check("place not told", says(own, 1920, 1080, 0, 0, 0, 0).empty());
  }
  puts(failed ? "FAILED" : "all passed");
  return failed != 0;
}
