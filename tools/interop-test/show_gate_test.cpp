// When 3D starts and stops on a display (src/stereo/show_gate.h). Native:
//   g++ -std=c++20 -I src tools/interop-test/show_gate_test.cpp -o /tmp/show_gate_test && /tmp/show_gate_test
#include "core/launch_display.h"
#include "stereo/show_gate.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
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
  const Flat* fault = nullptr;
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
  bool says(const char* s) const { return gate.why() && strstr(gate.why()->why, s); }
};
static constexpr Flat kMisplaced{"misplaced", "wrong-monitor", "Misplaced."};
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
    r.fault = &kMisplaced;
    check("a misplaced window: flat, says why", r.run(5) == State::flat && r.says("misplaced"));
    r.fault = nullptr;
    r.run(2);
    check("put right: 3D", r.gate.state() == State::pair);
    for (int i = 0; i < 200; ++i) r.fault = i % 2 ? &kMisplaced : nullptr, r.run(.3);
    check("a fault that comes and goes changes nothing", r.changes == 2);
    r.changes = 0;
    for (int i = 0; i < 40; ++i) r.fault = i % 2 ? &kMisplaced : nullptr, r.run(4);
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
      const Flat* f = place_fault(g, w, h, at);
      return std::string(f ? f->why : "");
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
  {
    // Quiver's codes (its sdk/quiver_mod.h, 3.7) and one sentence of at most 200 characters.
    const auto is = [](const Flat& f, const char* code) { return !strcmp(f.code, code) && (f.text ? strlen(f.text) <= 200 : !strcmp(code, "not-ready")); };
    check("wrong-monitor", is(kOtherMonitor, "wrong-monitor") && is(kNot3D, "wrong-monitor"));
    check("not-filling", is(kOutside, "not-filling") && is(kNotFilling, "not-filling") && is(kOtherShape, "not-filling") && is(kNarrow, "not-filling"));
    check("not-ready", is(kWaiting, "not-ready") && is(kSettling, "not-ready") && is(kNoPair, "not-ready") && is(kAsking, "not-ready"));
    check("a code of our own needs words", is(kNotSplit, "not-split") && kNotSplit.text);
    FlatNotice n;
    const auto code = [&](const Flat* f, double t, bool expected = true) { const Flat* s = n.step(f, expected, t); return std::string(s ? s->code : "") + (s && s->text ? "+" : ""); };
    check("starting: at once, without words", code(&kNoPair, 0) == "not-ready");
    check("a fault: not at once", code(&kOtherShape, 1) == "not-ready" && code(&kOtherShape, 5.9) == "not-ready");
    check("then with its words", code(&kOtherShape, 6.1) == "not-filling+");
    check("another one starts anew", code(&kOtherMonitor, 7) == "not-ready" && code(&kOtherMonitor, 12.1) == "wrong-monitor+");
    check("always on, on a 2D monitor: no notice", code(&kNot3D, 20, false) == "not-ready" && code(&kNot3D, 60, false) == "not-ready" && code(&kOtherMonitor, 70, false) == "not-ready");
    check("other reasons are told all the same", code(&kNotFilling, 80, false) == "not-ready" && code(&kNotFilling, 86, false) == "not-filling+");
    check("3D: nothing", code(nullptr, 13).empty() && code(&kOtherMonitor, 14) == "not-ready");
  }
  {
    using L = LaunchDisplay::Layout;
    const auto read = [](std::map<std::string, std::string> v) {
      return read_launch_display([&](const char* n) { const auto i = v.find(n); return i == v.end() ? std::string() : i->second; });
    };
    // What Quiver's test says it sends (quiverd/src/playon.rs, what_the_game_is_told_of_its_display).
    const auto two = read({{"QUIVER_DISPLAY_EYE", "5120x1440"}, {"QUIVER_DISPLAY_HZ", "240"}, {"QUIVER_DISPLAY_MODE", "2d"}, {"QUIVER_DISPLAY_SIZE", "5120x1440"}, {"QUIVER_DISPLAY_STEREO", "mono"}});
    check("a 2D launch", two.layout == L::mono && !two.for_3d() && two.auto_stereo() == 0 && two.width == 5120 && two.eye_width == 5120 && two.hz == 240);
    const auto three = read({{"QUIVER_DISPLAY_EYE", "1920x2160"}, {"QUIVER_DISPLAY_HZ", "165"}, {"QUIVER_DISPLAY_MODE", "3d"}, {"QUIVER_DISPLAY_SIZE", "3840x2160"}, {"QUIVER_DISPLAY_STEREO", "hsbs"}});
    check("a 3D launch", three.layout == L::hsbs && three.for_3d() && three.auto_stereo() == 1 && three.width == 3840 && three.eye_width == 1920 && three.eye_height == 2160);
    const auto xr = read({{"QUIVER_DISPLAY_MODE", "xr"}, {"QUIVER_DISPLAY_STEREO", "hsbs"}, {"QUIVER_DISPLAY_TRACKING", "eyes"}, {"QUIVER_DISPLAY_HZ", "164.98"}});
    check("an XR launch", xr.layout == L::hsbs && xr.tracking == "eyes" && xr.hz > 164.97 && !xr.width);
    const auto stream = read({{"QUIVER_DISPLAY_STEREO", "sbs"}});
    check("a stream", stream.layout == L::sbs && stream.auto_stereo() == 1);
    const auto none = read({});
    check("not told: the compositor is asked", !none.told() && !none.for_3d() && none.auto_stereo() == -1 && none.odd.empty());
    const auto odd = read({{"QUIVER_DISPLAY_STEREO", "htab"}, {"QUIVER_DISPLAY_SIZE", "3840x"}, {"QUIVER_DISPLAY_EYE", "-1x5"}, {"QUIVER_DISPLAY_HZ", "fast"}});
    check("words it doesn't know", odd.odd == "htab" && odd.auto_stereo() == -1 && !odd.told() && !odd.hz && !odd.eye_width);
    check("the person's own mono over a 3D launch", read({{"QUIVER_DISPLAY_MODE", "3d"}, {"QUIVER_DISPLAY_STEREO", "mono"}}).auto_stereo() == 0);
    check("a mode alone", read({{"QUIVER_DISPLAY_MODE", "2d"}}).auto_stereo() == 0 && read({{"QUIVER_DISPLAY_MODE", "3d"}}).auto_stereo() == 1);
  }
  {
    Shown at;
    at.place = 1, at.places = 2, at.width = 3840, at.height = 2160, at.surface_w = 3840, at.surface_h = 2160;
    const GameWindow wide{5120, 1440, 0, 2, 1920, 1080, 1920, 1080, true};
    const auto with = [&](auto&& f) { GameWindow g = wide; Shown a = at; f(g, a); return laid_out_elsewhere(g, 1920, 1080, a); };
    check("move: the report of 30 December", laid_out_elsewhere(wide, 1920, 1080, at));
    check("move: not on the right monitor", !with([](auto& g, auto&) { g.place = 1; }));
    check("move: not a window", !with([](auto& g, auto&) { g.covers = false; }));
    check("move: not one that is a part of the shown monitor", !with([](auto&, auto& a) { a.surface_w = 1920; }) && !with([](auto&, auto& a) { a.surface_x = 40; }));
    check("move: not without an answer, or with another number of monitors", !with([](auto&, auto& a) { a.place = -1; }) && !with([](auto& g, auto&) { g.place = -1; }) && !with([](auto& g, auto&) { g.places = 3; }));
    check("move: not a picture that fills it", !laid_out_elsewhere(wide, 3840, 2160, at));
    MoveToShown m;
    std::string at_s;
    for (int i = 0; i < 200; ++i) if (m.step(i >= 10, i / 10.)) at_s += std::to_string(i) + " ";
    check("move: after 1.5 s, again after 5 s, then never", at_s == "25 75 ");
    MoveToShown n;
    bool any = false;
    for (int i = 0; i < 200; ++i) any |= n.step(i % 14 != 0, i / 10.);
    check("move: not for a second at a time", !any);
  }
  puts(failed ? "FAILED" : "all passed");
  return failed != 0;
}
