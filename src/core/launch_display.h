#pragma once
// What Quiver told the game about the display it was started for ("Play on", its design/DISPLAY-PROFILES.md): five
// variables beside QUIVER_DISPLAY_STEREO, there before the first swapchain. Unset with "Automatic", with an older
// Quiver and without one; then the compositor alone is asked. Whether the window did land there, only the compositor
// knows. No Windows here: tools/interop-test/show_gate_test.cpp reads it.
#include <cstdio>
#include <cstdlib>
#include <string>

namespace aco {

struct LaunchDisplay {
  enum class Layout {
    none,  // not told
    mono,  // a launch in 2D: `auto` leaves 3D off
    hsbs,  // 3D on this desktop, half side by side; the mod tags its window
    sbs,   // a side-by-side stream; no tag
  };
  Layout layout = Layout::none;
  std::string mode, tracking;       // "2d", "3d", "xr"; with xr "eyes" or "openxr"
  int width = 0, height = 0;        // the whole picture, in the monitor's pixels
  int eye_width = 0, eye_height = 0;
  double hz = 0;
  std::string odd;                  // a layout this build doesn't know

  bool told() const { return layout != Layout::none || !mode.empty() || width; }
  bool for_3d() const { return layout == Layout::hsbs || mode == "3d" || mode == "xr"; }
  // [stereo] mode = auto: 1 on, 0 off, -1 not told (ask the compositor).
  int auto_stereo() const { return layout == Layout::none ? -1 : layout != Layout::mono; }
};

// `env`: a variable's value, "" when unset.
template <class Env>
LaunchDisplay read_launch_display(const Env& env) {
  LaunchDisplay d;
  const auto size = [&](const char* name, int& w, int& h) {
    int a = 0, b = 0, end = 0;
    const std::string v = env(name);
    if (sscanf(v.c_str(), "%dx%d%n", &a, &b, &end) == 2 && size_t(end) == v.size() && a > 0 && b > 0) w = a, h = b;
  };
  const std::string layout = env("QUIVER_DISPLAY_STEREO");
  d.mode = env("QUIVER_DISPLAY_MODE");
  if (layout == "sbs") d.layout = LaunchDisplay::Layout::sbs;
  else if (layout == "hsbs") d.layout = LaunchDisplay::Layout::hsbs;
  else if (layout == "mono") d.layout = LaunchDisplay::Layout::mono;
  else if (!layout.empty()) d.odd = layout;
  else if (d.mode == "2d") d.layout = LaunchDisplay::Layout::mono;
  else if (d.mode == "3d" || d.mode == "xr") d.layout = LaunchDisplay::Layout::hsbs;
  d.tracking = env("QUIVER_DISPLAY_TRACKING");
  size("QUIVER_DISPLAY_SIZE", d.width, d.height);
  size("QUIVER_DISPLAY_EYE", d.eye_width, d.eye_height);
  if (const double hz = atof(env("QUIVER_DISPLAY_HZ").c_str()); hz > 0 && hz < 10000) d.hz = hz;
  return d;
}

}  // namespace aco
