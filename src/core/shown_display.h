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
  char name[64] = {};
};

Shown shown_display();

// Why the window can't show a stereo pair where it is now, or null: Win32 and the compositor put it on different
// monitors, or its shape isn't the picture's. `width` x `height` is the swapchain's buffer.
const char* window_fault(HWND__* hwnd, unsigned width, unsigned height, const Shown& at);

}  // namespace aco
