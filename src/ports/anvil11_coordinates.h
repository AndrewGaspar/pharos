#pragma once

#include <windows.h>

namespace anvil11::coordinates {

void install();
void watch(HWND window);
bool set_windowed(bool windowed);
bool borderless_client(HWND window, RECT* client);
void window_message(HWND window, UINT message, LPARAM* param);
bool from_game();

}  // namespace anvil11::coordinates
