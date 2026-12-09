#pragma once

#include "fg/fg_d3d12.h"

namespace anvil11::fg {

void watch(IDXGISwapChain* sc);
void resize();
// Until eye-paired FG is active, stereo owns presentation and pauses mono interpolation.
void set_stereo_active(bool active);
// Thread-safe signal for depth collection on deferred D3D11 contexts.
bool capture_enabled();
bool present(IDXGISwapChain* sc, UINT sync, UINT flags, aco::PFN_RealPresent real, HRESULT* hr, uint64_t frames);

}  // namespace anvil11::fg
