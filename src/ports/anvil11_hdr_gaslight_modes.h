#pragma once

#include <dxgi.h>

#include <cstdint>
#include <span>

#include "ports/anvil11_hdr_layout.h"

namespace anvil11::hdr {

// r135 offered both the real 1080p eye mode and an alternate ultrawide mode.
// Keep the mode list's order and length while making that one alternate entry
// describe the same optical eye as the full-width carrier.
inline bool fit_gaslight_headless_modes(std::span<DXGI_MODE_DESC> modes, Extent output) {
  if (output != kNativeSbsOutput) return false;
  DXGI_MODE_DESC* alternate = nullptr;
  const DXGI_MODE_DESC* eye = nullptr;
  const DXGI_MODE_DESC* carrier = nullptr;
  for (auto& mode : modes) {
    const auto& rate = mode.RefreshRate;
    if (mode.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !rate.Denominator ||
        uint64_t(rate.Numerator) != 60ull * rate.Denominator || mode.Height != kLayoutOutput.height) continue;
    if (mode.Width == kLayoutOutput.width) {
      if (eye) return false;
      eye = &mode;
    } else if (mode.Width == kNativeSbsOutput.width) {
      if (carrier) return false;
      carrier = &mode;
    } else if (mode.Width == 2560) {
      if (alternate) return false;
      alternate = &mode;
    }
  }
  if (!alternate || !eye || !carrier) return false;
  *alternate = *eye;
  return true;
}

}  // namespace anvil11::hdr
