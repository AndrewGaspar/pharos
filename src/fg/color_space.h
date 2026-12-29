#pragma once
#include <dxgi1_4.h>

// The colour space of a swapchain. DXGI can't be asked for it, so `watch` follows the game's SetColorSpace1.
namespace aco::fg_color {
void watch(IDXGISwapChain* chain);
DXGI_COLOR_SPACE_TYPE space(IDXGISwapChain* chain, DXGI_FORMAT format);
bool supported(DXGI_COLOR_SPACE_TYPE space, DXGI_FORMAT format);
bool is_hdr(DXGI_COLOR_SPACE_TYPE space);
bool needs_pq(DXGI_COLOR_SPACE_TYPE space, DXGI_FORMAT format);
} // namespace aco::fg_color
