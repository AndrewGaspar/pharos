#pragma once

#include <windows.h>

namespace anvil11::coordinates {

void install();
void watch(HWND window);
void window_message(HWND window, UINT message, LPARAM* param);
bool from_game();

}  // namespace anvil11::coordinates
