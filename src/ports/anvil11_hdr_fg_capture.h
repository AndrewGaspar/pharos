#pragma once

#include <atomic>
#include <cstdint>
#include <d3d11.h>

namespace anvil11::hdr_fg_capture {

extern std::atomic<bool> active;
void register_lab();
void poll();
uint64_t other_present();

// Only the inline mono FG path supplies labels. Reacquire the real physical image
// immediately before the driver call and keep it only for a successful Present.
uint64_t before(IDXGISwapChain* chain, ID3D11Texture2D* submitted, uint64_t serial,
                unsigned index, unsigned multiplier);
void after(uint64_t ticket, HRESULT result);

}  // namespace anvil11::hdr_fg_capture
