// When 3D starts and stops on a display (src/stereo/show_gate.h). Native:
//   g++ -std=c++20 -I src tools/interop-test/show_gate_test.cpp -o /tmp/show_gate_test && /tmp/show_gate_test
#include "stereo/show_gate.h"

#include <cstdio>
#include <cstring>
#include <functional>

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
  puts(failed ? "FAILED" : "all passed");
  return failed != 0;
}
