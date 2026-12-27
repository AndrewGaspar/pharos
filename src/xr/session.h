#pragma once
#include <d3d11.h>

#include <string>

#include "head/window.h"

namespace aco::xr {
// An OpenXR session that shows the game's finished stereo picture and says where the viewer's eyes are
// (docs/OPENXR.md). It runs on a thread and a D3D11 device of its own: the game's threads only copy the
// picture into a shared texture and never wait for the runtime.

// Hands over a finished picture, left and right eye side by side. The first one starts the session. (Not for a 2D
// picture: when both views show the same image, DisplayXR leaves 3D and fills the window with it.)
// Returns quickly whatever the runtime does; without a runtime it does nothing after the first try.
void session_show(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* picture);
// Ends the session in the background, or allows another try after a failure.
void session_stop();
// The viewer's eyes, metres from the centre of the picture on the display, held and eased while tracking is
// lost. False while no session has located them. `rest` is the nominal viewer.
bool session_eyes(const head::Eyes& rest, head::Eyes& out);
float session_width();         // of the picture on the display, metres; 0 = not known
std::string session_status();  // JSON
}  // namespace aco::xr
