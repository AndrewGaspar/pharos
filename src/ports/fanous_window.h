#pragma once
#include <windows.h>

// The one-eye window: with full side by side the display is two eyes wide, and Mirage may follow its window. With [stereo]
// eye_window=1 the game sees a window one eye wide; the window itself, DXVK's surface and the display stay as they are.
// Everything here does nothing until the key has been 1 once. It can be changed while the game runs.
namespace fanous::window {
void configure();  // reads the key: when the device is made, and when fanous.ini has changed
// The game's window has a swapchain of full width, for which the game asked for this width (0: its window's).
void watch(HWND window, UINT asked);
// The width of the picture that the game means when it asks DXGI for `asked`. DXGI takes 0 as the window's real width, which is two
// eyes; the game was told one. A width of the whole window means one eye as well while the one-eye window is on.
UINT one_eye_picture(HWND window, UINT asked);
}  // namespace fanous::window
