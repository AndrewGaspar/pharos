#pragma once
#include <dxgi.h>

namespace aco {
// The game following its display's size (a phone streaming at its own shape; docs/PORTS.md, Touch).
void display_init();                         // lab verbs; the viewport subscription
void display_on_present(IDXGISwapChain* sc);  // the presenting swapchain, every frame
void display_shutdown();                      // process exit: the game's ini guard
}  // namespace aco
