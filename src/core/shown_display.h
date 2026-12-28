#pragma once
// What the game's window is shown on: the one place that knows. Today it asks HypXRland (core/hyprland.h) and reads
// Quiver's display hint. When Quiver tells the game which display it was started for, and its layout and size, that
// goes into shown_display() and nothing else changes.

struct HWND__;

namespace aco {

struct Shown {
  enum class Panel {
    unknown,       // nobody can say, or the answer is still to come (`asked`)
    flat,
    side_by_side,  // always side by side: glasses in their 3D mode, a side-by-side stream
    switching,     // an ordinary monitor that turns 3D on while a stereo window is on it: Odyssey 3D
  };
  Panel panel = Panel::unknown;
  bool asked = false;         // somebody was asked; unknown may still become known
  bool tags = false;          // the compositor splits the windows we tag, and no others
  bool split = false;         // it splits this one now
  int width = 0, height = 0;  // the monitor's pixels (one eye's on a side-by-side output)
  double hz = 0;
  int place = -1, places = 0;  // which monitor from the left in X's layout, of how many
  char name[64] = {};
  // The window's surface as the compositor has it, in the monitor's pixels from its corner. surface_w = 0: not told.
  int surface_x = 0, surface_y = 0, surface_w = 0, surface_h = 0;

  bool same_place(const Shown& o) const {
    return tags == o.tags && place == o.place && width == o.width && height == o.height && surface_x == o.surface_x && surface_y == o.surface_y &&
           surface_w == o.surface_w && surface_h == o.surface_h;
  }
};

Shown shown_display();

// The same window as the game sees it through Win32.
struct GameWindow {
  int own_w = 0, own_h = 0;        // its monitor's own size (0 = not known)
  int place = -1, places = 0;      // which from the left, of how many
  int mode_w = 0, mode_h = 0;      // that monitor now, in the mode the game asked for
  int client_w = 0, client_h = 0;
  bool covers = false;             // it covers that monitor: a fullscreen game
};

// Why the window can't show a stereo pair where it is now, or null. The compositor splits the window's surface in the
// middle, so the middle of the game's picture has to be there. `width` x `height` is the swapchain's buffer.
inline const char* place_fault(const GameWindow& g, int width, int height, const Shown& at) {
  if (!at.tags || !at.width || !at.height) return nullptr;
  const auto apart = [](int a, int b, int by) { return a - b > by || b - a > by; };
  // Two monitors of one size differ only in this. It does no harm to a picture that needs no enlarging and fills the monitor.
  const bool whole = width == at.width && height == at.height && at.surface_x == 0 && at.surface_y == 0 && at.surface_w == width && at.surface_h == height;
  if (g.place >= 0 && at.place >= 0 && g.places == at.places && g.place != at.place && !whole) return "the game thinks it's on another monitor";
  if (g.own_w && g.own_h && (apart(g.own_w, at.width, 2) || apart(g.own_h, at.height, 2)))
    return "the game thinks it's on another monitor";
  if (at.surface_w && at.surface_h) {
    // A window that sticks out a little is split right, only cut.
    if (at.surface_x * 10 < -at.surface_w || at.surface_y * 10 < -at.surface_h ||
        (at.surface_x + at.surface_w - at.width) * 10 > at.surface_w || (at.surface_y + at.surface_h - at.height) * 10 > at.surface_h)
      return "part of the game's window is outside the display";
    if (g.covers && (apart(at.surface_w, at.width, 4) || apart(at.surface_h, at.height, 4)))  // whole logical pixels, scaled
      return "the game's window doesn't fill the display";
  }
  if (width && height && g.client_w > 0 && g.client_h > 0) {
    const double shape = double(g.client_w) * height / (double(g.client_h) * width);
    if (shape < .97 || shape > 1.03) return "the window's shape isn't the picture's";
  }
  // Wine keeps a mode's shape. Bars above and below leave the middle where it is; bars at the sides are part of an
  // eye's half.
  if (g.covers && g.own_w && g.own_h && g.mode_w && g.mode_h && double(g.mode_w) * g.own_h < .97 * g.mode_h * g.own_w)
    return "the game's size is narrower than the display";
  return nullptr;
}

// The same for a real window, with what was compared in the log.
const char* window_fault(HWND__* hwnd, unsigned width, unsigned height, const Shown& at);

}  // namespace aco
