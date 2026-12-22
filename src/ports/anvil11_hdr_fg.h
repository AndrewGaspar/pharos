#pragma once

#include <wrl/client.h>

#include "dlss/upscaler.h"

namespace anvil11::hdr {

// Render-thread snapshot taken inside the successful HDR evaluation, before its camera history
// advances. Unpublished frames may keep their private allocations for the next evaluation.
struct FgMotion {
  Microsoft::WRL::ComPtr<ID3D11Texture2D> depth, vectors;
  aco::FgCamera camera{};
  uint64_t frame = 0;
  float jitter_x = 0, jitter_y = 0;  // as FgInputs
};

}  // namespace anvil11::hdr
