#pragma once

#include <dxgi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

#include "ports/anvil11_hdr_layout.h"

namespace anvil11::hdr {

inline constexpr uintptr_t kGaslightModeReturn = 0x1d35bde;
inline constexpr uintptr_t kGaslightModeStart = 0x1d35bc8;
inline constexpr uintptr_t kGaslightOutputStart = 0x1d35ff0;

// Rayblaster r136 captured both sites from the running title. The four-byte
// virtual call at 0x1d35bda fills the modes. The adjacent call reads GetDesc.
inline constexpr std::array<uint8_t, 33> kGaslightModeSignature{
    0x45, 0x33, 0xc0, 0x8b, 0xd5, 0x49, 0x8b, 0xce, 0x48, 0x89, 0x44, 0x24, 0x20, 0x66, 0x89, 0x5c, 0x24, 0x5a,
    0x41, 0xff, 0x52, 0x40, 0x44, 0x0f, 0xb7, 0x54, 0x24, 0x5a, 0x48, 0x8b, 0x4c, 0x24, 0x50};
inline constexpr std::array<uint8_t, 28> kGaslightOutputSignature{
    0x48, 0x8b, 0x4c, 0x24, 0x58, 0x48, 0x8d, 0x55, 0x10, 0x48, 0x8b, 0x01, 0xff, 0x50, 0x38, 0x41, 0x8b, 0x4d,
    0x08, 0x41, 0x0f, 0xb7, 0x45, 0x0a, 0x0f, 0x28, 0x45, 0x50};

constexpr bool gaslight_mode_caller(uintptr_t site, std::span<const uint8_t> mode, std::span<const uint8_t> output) {
  return site == kGaslightModeReturn && std::ranges::equal(mode, kGaslightModeSignature) &&
         std::ranges::equal(output, kGaslightOutputSignature);
}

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

// The same choice without HDR, at any refresh rate: on a side-by-side display (3840x1080, two 1920x1080
// eyes) Syndicate takes the widest mode of the display's height that it has an aspect class for, 2560x1080,
// and renders that while the port expects one eye (rayblaster r174-r176: flat, no DLSS). Show such modes
// as the eye. The list keeps its order, length and refresh rates. Returns how many modes changed.
template <class Mode>
inline unsigned fit_gaslight_stream_modes(std::span<Mode> modes, Extent carrier) {
  const Extent eye{carrier.width / 2, carrier.height};
  if (!eye.width || !eye.height) return 0;
  if (std::ranges::none_of(modes, [&](const Mode& m) { return m.Width == eye.width && m.Height == eye.height; })) return 0;
  unsigned changed = 0;
  for (auto& mode : modes) {
    if (mode.Height != eye.height || mode.Width <= eye.width || mode.Width >= carrier.width) continue;
    mode.Width = eye.width;
    ++changed;
  }
  return changed;
}

}  // namespace anvil11::hdr
