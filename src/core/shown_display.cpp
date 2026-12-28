#include "core/shown_display.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "core/hyprland.h"
#include "core/log.h"

namespace aco {

Shown shown_display() {
  Shown s;
  if (display_hint_sbs()) {  // the stream client splits the picture, not a compositor here
    s.panel = Shown::Panel::side_by_side;
    return s;
  }
  s.asked = hypr_available();
  HyprView v;
  if (!s.asked || !hypr_view(v)) return s;
  s.panel = v.layout == "sbs" ? Shown::Panel::side_by_side : v.layout == "sr" ? Shown::Panel::switching : Shown::Panel::flat;
  s.tags = v.splits;
  s.split = v.client_layout == "hsbs";
  s.width = v.width;
  s.height = v.height;
  s.hz = v.hz;
  snprintf(s.name, sizeof s.name, "%s", v.monitor.c_str());
  return s;
}

// X calls one monitor the main one, and a game that changes the display mode or puts its window at 0,0 means that one.
// When the compositor shows the window on another monitor, Wine's idea of the window (its place, its size, where the
// pointer is) belongs to the wrong monitor: the picture is stretched and the pointer sticks to an edge
// (docs/STEREO.md, "Which monitor"). The registry's mode is the monitor's own, whatever mode the game asked for.
const char* window_fault(HWND hwnd, unsigned width, unsigned height, const Shown& at) {
  if (!at.tags || !at.width || !IsWindow(hwnd)) return nullptr;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof mi;
  DEVMODEW own{};
  own.dmSize = sizeof own;
  RECT c{};
  if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi) &&
      EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &own) && own.dmPelsWidth && own.dmPelsHeight &&
      (std::abs(int(own.dmPelsWidth) - at.width) > 2 || std::abs(int(own.dmPelsHeight) - at.height) > 2)) {
    static bool told = false;
    if (!told)
      ACO_LOG("display: Wine has the window on a %lux%lu monitor, it's shown on %s (%dx%d)", own.dmPelsWidth,
              own.dmPelsHeight, at.name, at.width, at.height);
    told = true;
    return "the game thinks it's on another monitor";
  }
  if (width && height && GetClientRect(hwnd, &c) && c.right > 0 && c.bottom > 0 &&
      std::fabs(double(c.right) * height / (double(c.bottom) * width) - 1) > .03)
    return "the window's shape isn't the picture's";
  return nullptr;
}

}  // namespace aco
