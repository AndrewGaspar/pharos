#pragma once
#include <d3d11.h>

#include <string>

#include "head/window.h"

namespace aco::xr {
// An OpenXR session that shows the game's finished picture and says where the viewer's eyes are (docs/OPENXR.md):
// on a 3D panel as the panel's own picture, in a headset as a screen that stands in the room. One session for as
// long as the game runs. It has a thread and a D3D11 device of its own: the game's threads only copy the picture
// into a shared texture and never wait for the runtime.

struct Options {
  enum Display { automatic, headset, panel } display = automatic;
  bool in_process_on_nvidia = false;                // DisplayXR there can crash the game
  float panel_width = .597f, panel_distance = .6f;  // the picture on a panel, and its nominal viewer, metres
  float width = 0, distance = 2, height = 0;  // of the screen in a headset, metres; width 0 = what its view allows
  float predict = 1;                          // share of the picture's delay the eyes are predicted ahead by
  bool projection = false;                    // the screen as a projection layer, not quads (to compare)
};
void session_options(const Options& o);

enum class Layout { flat, squeezed, full };  // one picture | both eyes side by side, each half or all of its width
// Hands over a finished picture. The first one starts the session. Returns quickly whatever the runtime does.
void session_show(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* picture, Layout layout);
void session_blank();     // nothing to show for now; the session goes on
void session_stop();      // ends the session in the background, or allows another try after a failure
void session_recentre();  // puts the screen in front of the player again

// The viewer's eyes, metres from the centre of the picture, held and eased while tracking is lost. False while no
// session has located them.
bool session_eyes(const head::Eyes& rest, head::Eyes& out);
struct Screen {
  float width = 0, distance = 0;  // metres, and of the nominal viewer; width 0 = not known
  bool headset = false;
};
Screen session_screen();
std::string session_status();  // JSON
}  // namespace aco::xr
