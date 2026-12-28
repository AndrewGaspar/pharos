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
}  // namespace

// X calls one monitor the main one, and a game that changes the display mode or puts its window at 0,0 means that one.
// When the compositor shows the window on another monitor, Wine's idea of the window (its place, its size, where the
// pointer is) belongs to the wrong monitor: the picture is stretched, cut or in one part of the surface, and the
// pointer sticks to an edge (docs/STEREO.md, "Which monitor").
const Flat* window_fault(HWND hwnd, unsigned width, unsigned height, const Shown& at) {
  if (!at.tags || !at.width || !IsWindow(hwnd)) return nullptr;
  GameWindow g;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof mi;
  RECT c{}, w{};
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

}  // namespace aco
