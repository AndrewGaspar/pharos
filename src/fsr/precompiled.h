#pragma once
#include <cstddef>
#include <cstdint>

#include "fsr/shaders.h"

// FSR 3.1's D3D11 shaders compiled at build time (DXBC, cs_5_0): every variant hlsl::all_variants()
// lists, compiled by fsr_precompile.exe (src/fsr/precompile_main.cpp) with Microsoft's d3dcompiler_47
// under Wine and embedded as generated/fsr_dxbc.inc (cmake/fsr_precompile.sh). Built with
// -DFSR_PRECOMPILE=OFF the table is empty and every shader compiles at runtime, as before.
namespace aco::fsr {

struct Precompiled {
  uint32_t effect, pass, flags;
  bool msad4;  // the optical flow search's msad4 path (FFX_PREFER_WAVE64)
  bool half;   // compiled with FFX_HALF=1 (an fp16 key whose fp16 build failed is stored without it)
  const char* data;
  size_t size;
};

// The precompiled variant for `key`, or null.
const Precompiled* precompiled_find(Key key, bool msad4);
size_t precompiled_count();
// The compiler that built them ("d3dcompiler_47.dll 10.0.26100.7705"), or "" when the table is empty.
const char* precompiled_compiler();

}  // namespace aco::fsr
