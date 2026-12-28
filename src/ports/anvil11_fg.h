#pragma once

#include "fg/fg_d3d12.h"

namespace anvil11::fg {

void watch(IDXGISwapChain* sc);
void resize();
// Thread-safe signal for depth collection on deferred D3D11 contexts.
bool capture_enabled();
// Frame generation is switched on ([fg] enabled or its hotkey) and can still start.
bool switched_on();
void lab_start();  // start D3D12 and NGX with the next frame, wherever the game is
// The frame generator an HDR frame would get is DLSS-G (FSR's is SDR only).
bool dlss_g();
bool present(IDXGISwapChain* sc, UINT sync, UINT flags, aco::PFN_RealPresent real, HRESULT* hr, uint64_t frames,
             bool stereo_image, bool hdr_chain);

}  // namespace anvil11::fg
