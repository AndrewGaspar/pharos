#pragma once
// What the game's window is shown on: the one place that knows. HypXRland says where the window is (core/hyprland.h);
// until it has, the size is that of the display Quiver started the game for (core/launch_display.h).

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
  int width = 0, height = 0;  // the monitor's pixels (one eye's on a side-by-side output); while unknown, Quiver's word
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

// Why the window shows the game's own flat picture: `why` for the options page and pharos.log; for Quiver's notice a
// `code` (quiver_set_stereo_layout_reason in quiver_mod.h; "not-ready" and "off" show nothing) and a sentence.
struct Flat {
  const char* why;
  const char* code;
  const char* text = nullptr;
};
inline constexpr Flat kOtherMonitor{"the game thinks it's on another monitor", "wrong-monitor", "The game takes another monitor for its own, so its picture doesn't fit this one."};
inline constexpr Flat kNot3D{"this isn't a 3D display", "wrong-monitor", "The game's window is on a display without 3D."};
inline constexpr Flat kOutside{"part of the game's window is outside the display", "not-filling", "Part of the game's window is outside the display."};
inline constexpr Flat kNotFilling{"the game's window doesn't fill the display", "not-filling", "The game's window doesn't fill the display."};
inline constexpr Flat kOtherShape{"the window's shape isn't the picture's", "not-filling", "The game's window has another shape than its picture."};
inline constexpr Flat kNarrow{"the game's size is narrower than the display", "not-filling", "The game's size is narrower than the display. Choose the display's own size in the game's options."};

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
inline const Flat* place_fault(const GameWindow& g, int width, int height, const Shown& at) {
  if (!at.tags || !at.width || !at.height) return nullptr;
  const auto apart = [](int a, int b, int by) { return a - b > by || b - a > by; };
  // Two monitors of one size differ only in this. It does no harm to a picture that needs no enlarging and fills the monitor.
  const bool whole = width == at.width && height == at.height && at.surface_x == 0 && at.surface_y == 0 && at.surface_w == width && at.surface_h == height;
  if (g.place >= 0 && at.place >= 0 && g.places == at.places && g.place != at.place && !whole) return &kOtherMonitor;
  if (g.own_w && g.own_h && (apart(g.own_w, at.width, 2) || apart(g.own_h, at.height, 2)))
    return &kOtherMonitor;
  if (at.surface_w && at.surface_h) {
    // A window that sticks out a little is split right, only cut.
    if (at.surface_x * 10 < -at.surface_w || at.surface_y * 10 < -at.surface_h ||
        (at.surface_x + at.surface_w - at.width) * 10 > at.surface_w || (at.surface_y + at.surface_h - at.height) * 10 > at.surface_h)
      return &kOutside;
    if (g.covers && (apart(at.surface_w, at.width, 4) || apart(at.surface_h, at.height, 4)))  // whole logical pixels, scaled
      return &kNotFilling;
  }
  if (width && height && g.client_w > 0 && g.client_h > 0) {
    const double shape = double(g.client_w) * height / (double(g.client_h) * width);
    if (shape < .97 || shape > 1.03) return &kOtherShape;
  }
  // Wine keeps a mode's shape. Bars above and below leave the middle where it is; bars at the sides are part of an
  // eye's half.
  if (g.covers && g.own_w && g.own_h && g.mode_w && g.mode_h && double(g.mode_w) * g.own_h < .97 * g.mode_h * g.own_w)
    return &kNarrow;
  return nullptr;
}

// Whether a fullscreen game is laid out for one monitor and shown on another, beyond doubt: both sides know which from
// the left, of equally many, and the compositor has the window over the whole of its monitor. A window that doesn't
// cover Wine's monitor is one somebody placed, and a picture that fills the shown monitor is right as it is.
inline bool laid_out_elsewhere(const GameWindow& g, int width, int height, const Shown& at) {
  const auto close_to = [](int a, int b) { return a - b <= 4 && b - a <= 4; };
  if (!g.covers || g.place < 0 || at.place < 0 || g.places != at.places || g.place == at.place) return false;
  if (at.surface_x || at.surface_y || !at.width || !close_to(at.surface_w, at.width) || !close_to(at.surface_h, at.height)) return false;
  return width != at.width || height != at.height;
}

// When the window is moved to the monitor it's shown on. The game looks for its monitor again by itself a few times
// while it starts, so only once it has been wrong for a while; twice in a run, since a move that doesn't help twice won't.
class MoveToShown {
 public:
  static constexpr double kLasts = 1.5, kAgain = 5;  // seconds
  static constexpr int kTries = 2;

  bool step(bool wrong, double now) {
    if (!wrong) since_ = -1;
    else if (since_ < 0) since_ = now;
    if (!wrong || tries_ == kTries || now - since_ < (tries_ ? kAgain : kLasts)) return false;
    since_ = now;
    ++tries_;
    return true;
  }
  int tries() const { return tries_; }

 private:
  double since_ = -1;
  int tries_ = 0;
};

// Every frame; `now` in seconds. Moves this process's fullscreen window to the monitor it's shown on, by the above.
void move_to_shown(HWND__* hwnd, unsigned width, unsigned height, double now);

// place_fault() for a real window, with what was compared in the log.
const Flat* window_fault(HWND__* hwnd, unsigned width, unsigned height, const Shown& at);

}  // namespace aco
