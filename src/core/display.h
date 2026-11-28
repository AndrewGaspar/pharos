#pragma once
#include <dxgi.h>

namespace aco {
// The game following its display's size (a phone streaming at its own shape; docs/PORTS.md, Touch).
void display_init();                         // lab verbs; the viewport subscription
void display_on_present(IDXGISwapChain* sc);  // the presenting swapchain, every frame
// The game's window, once known (its swapchain's creation in a side-by-side stream; else the first
// Present): its size messages are watched from then on.
void display_on_window(HWND hwnd);
void display_shutdown();                      // process exit: the game's ini guard
// The size the game is told its window's client area has (WM_SIZE, GetClientRect); 0, 0 = the
// real one. A change posts a WM_SIZE, so the game resizes its swapchain to it (core/vswap.h).
void display_set_virtual_size(int w, int h);
// The game's window's real client size (not the virtual one); false before the window exists.
bool display_real_client(int* w, int* h);
}  // namespace aco
