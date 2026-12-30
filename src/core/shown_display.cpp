#include "core/shown_display.h"

#include <windows.h>

#include <cstdio>

#include "core/hyprland.h"
#include "core/log.h"

namespace aco {

Shown shown_display() {
  Shown s;
  if (display_hint_sbs()) {  // the stream client splits the picture, not a compositor here
    s.panel = Shown::Panel::side_by_side;
    return s;
  }
  const LaunchDisplay& told = launch_display();
  s.width = told.width, s.height = told.height, s.hz = told.hz;
  s.asked = hypr_available();
  HyprView v;
  if (!s.asked || !hypr_view(v)) return s;
  s.panel = v.layout == "sbs" ? Shown::Panel::side_by_side : v.layout == "sr" ? Shown::Panel::switching : Shown::Panel::flat;
  s.tags = v.splits;
  s.split = v.client_layout == "hsbs";
  s.width = v.width;
  s.height = v.height;
  s.hz = v.hz;
  s.place = v.place;
  s.places = v.places;
  snprintf(s.name, sizeof s.name, "%s", v.monitor.c_str());
  s.surface_x = v.client_x;
  s.surface_y = v.client_y;
  s.surface_w = v.client_w;
  s.surface_h = v.client_h;
  return s;
}

namespace {
// The monitor's own mode and place, whatever mode the game asked for.
bool own_mode(const wchar_t* device, DEVMODEW& own) {
  own = {};
  own.dmSize = sizeof own;
  return EnumDisplaySettingsW(device, ENUM_REGISTRY_SETTINGS, &own);
}

struct Seen {
  GameWindow g;
  RECT window{};
};
Seen look_at(HWND hwnd) {
  Seen seen;
  GameWindow& g = seen.g;
  RECT& w = seen.window;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof mi;
  RECT c{};
  if (GetClientRect(hwnd, &c)) g.client_w = c.right, g.client_h = c.bottom;
  if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
    const RECT& m = mi.rcMonitor;
    g.mode_w = m.right - m.left, g.mode_h = m.bottom - m.top;
    g.covers = GetWindowRect(hwnd, &w) && w.left <= m.left && w.top <= m.top && w.right >= m.right && w.bottom >= m.bottom;
    if (DEVMODEW own; own_mode(mi.szDevice, own)) {
      g.own_w = own.dmPelsWidth, g.own_h = own.dmPelsHeight;
      struct Rank { LONG x; int left = 0, all = 0; } rank{own.dmPosition.x};
      EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, RECT*, LPARAM p) -> BOOL {
        auto& r = *reinterpret_cast<Rank*>(p);
        MONITORINFOEXW i{};
        i.cbSize = sizeof i;
        DEVMODEW o;
        if (GetMonitorInfoW(m, &i) && own_mode(i.szDevice, o)) ++r.all, r.left += o.dmPosition.x < r.x;
        return TRUE;
      }, reinterpret_cast<LPARAM>(&rank));
      g.place = rank.left, g.places = rank.all;
    }
  }
  return seen;
}

struct Monitors {
  int place;  // wanted, from the left
  int width, height;
  bool found = false;
  RECT now{};  // where it is in the mode the game asked for
};
// The monitor `place` from the left, if it's the size the compositor says.
Monitors find_monitor(int place, int width, int height) {
  Monitors want{place, width, height};
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, RECT*, LPARAM p) -> BOOL {
    auto& want = *reinterpret_cast<Monitors*>(p);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    DEVMODEW own;
    if (!GetMonitorInfoW(m, &mi) || !own_mode(mi.szDevice, own)) return TRUE;
    struct Rank { LONG x; int left = 0; } rank{own.dmPosition.x};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, RECT*, LPARAM p) -> BOOL {
      auto& r = *reinterpret_cast<Rank*>(p);
      MONITORINFOEXW i{};
      i.cbSize = sizeof i;
      DEVMODEW o;
      if (GetMonitorInfoW(m, &i) && own_mode(i.szDevice, o)) r.left += o.dmPosition.x < r.x;
      return TRUE;
    }, reinterpret_cast<LPARAM>(&rank));
    if (rank.left != want.place || int(own.dmPelsWidth) != want.width || int(own.dmPelsHeight) != want.height) return TRUE;
    want.found = true;
    want.now = mi.rcMonitor;
    return FALSE;
  }, reinterpret_cast<LPARAM>(&want));
  return want;
}
}  // namespace

// X calls one monitor the main one, and a game that changes the display mode or puts its window at 0,0 means that one.
// When the compositor shows the window on another monitor, Wine's idea of the window (its place, its size, where the
// pointer is) belongs to the wrong monitor: the picture is stretched, cut or in one part of the surface, and the
// pointer sticks to an edge (docs/STEREO.md, "Which monitor").
const Flat* window_fault(HWND hwnd, unsigned width, unsigned height, const Shown& at) {
  if (!at.tags || !at.width || !IsWindow(hwnd)) return nullptr;
  const auto [g, w] = look_at(hwnd);
  const Flat* fault = place_fault(g, width, height, at);
  static const Flat* told = nullptr;
  if (fault && fault != told)
    ACO_LOG("display: %s: Wine has the window at %ld,%ld %ldx%ld on monitor %d of %d (%dx%d) in %dx%d, picture %ux%u; it's shown on "
            "%s, %d of %d (%dx%d), surface %dx%d at %d,%d", fault->why, w.left, w.top, w.right - w.left, w.bottom - w.top, g.place + 1, g.places, g.own_w, g.own_h,
            g.mode_w, g.mode_h, width, height, at.name, at.place + 1, at.places, at.width, at.height, at.surface_w, at.surface_h, at.surface_x,
            at.surface_y);
  if (fault) told = fault;
  return fault;
}

// The state above, put right without waiting for the person to leave the window and come back. Wine asks X for the
// monitor under a window it moves itself, and Origins goes fullscreen again where its window is after a WM_MOVE or
// WM_WINDOWPOSCHANGED onto another monitor (0xa60b80, 0xa6c690; static). It ignores both while another window has the
// focus, so nothing is done then; it also calls SetForegroundWindow on the way, which changes nothing if it's in front.
void move_to_shown(HWND hwnd, unsigned width, unsigned height, double now) {
  static MoveToShown move;
  static double looked = -1, changed = now, moved = now;
  static Shown was;
  static RECT rect{};
  static bool wrong = false;
  // Nothing is left to do after the last try; for a while longer it is watched whether that one helped.
  if (move.tries() == MoveToShown::kTries && (!wrong || now - moved > 10)) return;
  if (looked >= 0 && now - looked < .25) return;
  looked = now;
  const Shown at = shown_display();
  RECT r{};
  if (at.place < 0 || !IsWindow(hwnd) || !GetWindowRect(hwnd, &r)) return;
  if (!at.same_place(was) || !EqualRect(&r, &rect)) was = at, rect = r, changed = now;
  if (!wrong && now - changed > 5) return;  // settled, and right
  const bool before = wrong;
  wrong = !IsIconic(hwnd) && laid_out_elsewhere(look_at(hwnd).g, width, height, at);
  if (before && !wrong && move.tries()) ACO_LOG("display: the game's window is on %s now", at.name);
  if (!move.step(wrong && GetForegroundWindow() == hwnd, now)) return;
  const Monitors to = find_monitor(at.place, at.width, at.height);
  if (!to.found) {
    ACO_LOG("display: the game is laid out for another monitor than %s, which Wine doesn't list", at.name);
    return;
  }
  const RECT& m = to.now;
  moved = now;
  ACO_LOG("display: the game is laid out for another monitor; moving its window from %ld,%ld to %s at %ld,%ld %ldx%ld (%d of %d)", r.left, r.top,
          at.name, m.left, m.top, m.right - m.left, m.bottom - m.top, move.tries(), MoveToShown::kTries);
  SetWindowPos(hwnd, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

}  // namespace aco
