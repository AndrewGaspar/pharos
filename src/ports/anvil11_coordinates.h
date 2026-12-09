#pragma once

#include <windows.h>

namespace anvil11::coordinates {

void install();
void watch(HWND window);
void plan_monitor_client(HWND window, UINT width, UINT height);
bool planned_client_size(HWND window, UINT* width, UINT* height);
bool set_windowed(bool windowed);
bool monitor_filling_client(HWND window, RECT* client);
bool borderless_client(HWND window, RECT* client);
void window_message(HWND window, UINT message, LPARAM* param);
bool from_game();

}  // namespace anvil11::coordinates
