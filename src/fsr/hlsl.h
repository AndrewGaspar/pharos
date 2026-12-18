#pragma once
#include <d3dcompiler.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "fsr/shaders.h"

// FSR 3.1's HLSL as Pharos compiles it for D3D11 (cs_5_0): the SDK's files (embedded at build time,
// cmake/embed_fsr_hlsl.cmake), the patches fxc needs, the defines of each permutation and the list of
// permutations the D3D11 backend asks for. Shared by the runtime (shaders.cpp: bindings, and the
// runtime compile of a variant that wasn't precompiled) and the build's precompiler
// (fsr_precompile.exe, src/fsr/precompile_main.cpp, run under Wine with Microsoft's d3dcompiler_47):
// both compile exactly the same text with the same defines and flags.
namespace aco::fsr::hlsl {

struct EmbeddedFile {
  const char* name;
  const unsigned char* data;
  size_t size;
};

// An embedded file by its include name (relative to sdk/include/FidelityFX/gpu; pass files are "pass/...").
const EmbeddedFile* find_file(const char* name);
std::string text_of(const EmbeddedFile* f);

const char* effect_name(uint32_t effect);
// (effect, pass) -> the SDK's pass file ("pass/ffx_..._pass.hlsl"), or null.
const char* pass_file(uint32_t effect, uint32_t pass);
// The pass file's text as it is compiled (empty if there is none).
std::string pass_source(uint32_t effect, uint32_t pass);

// Serves the embedded headers, patched where fxc needs it. Logs (ACO_LOG) a header that no longer
// matches its patches; that header is then served empty, so its passes fail visibly.
struct Include final : ID3DInclude {
  HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, const char* name, const void*, const void** data, UINT* bytes) override;
  HRESULT STDMETHODCALLTYPE Close(const void*) override { return S_OK; }
};

// The permutation's preprocessor definitions (null-terminated). `msad4` selects the optical flow
// search's msad4 path (FFX_PREFER_WAVE64), off by default (shaders.cpp, PHAROS_FSR_MSAD4).
std::vector<D3D_SHADER_MACRO> defines(Key key, bool half, bool msad4);
// The FP16 permutation bit of each effect (*_SHADER_PERMUTATION_ALLOW_FP16).
uint32_t half_bit(uint32_t effect);
// Whether `key` is compiled with FFX_HALF=1. The SDK's host code sets the FP16 bit on every pass but
// RCAS, but AMD's shader blobs (sdk/src/backends/shared/blob_accessors/*_shaderblobs.cpp) have FP16
// builds only of the upscaler's shading change, prepare reactivity, accumulate (+ sharpen) and
// reactive generator passes; every other pass ignores the bit. Two of those others don't work in FP16
// at all: the luma and shading change pyramids' FFX_HALF paths are stubs (SpdLoadH, SpdLoadSourceImageH
// and SpdStoreH do nothing), so built with FFX_HALF they write nothing. Frame interpolation and
// optical flow have no FP16 builds.
bool uses_half(Key key);
// The pass source with the lines of inactive #if/#ifdef/#ifndef/#else branches removed, evaluated
// against defines(key, ...): the bindings are read from this, so a binding #defined in a branch the
// permutation doesn't compile (the accumulate pass's DILATED_MOTION_VECTORS / INPUT_MOTION_VECTORS,
// both slot 2) isn't bound.
std::string active_source(const std::string& src, Key key, bool msad4);
// The compile call's target, entry point and flags.
constexpr const char* kEntry = "CS";
constexpr const char* kTarget = "cs_5_0";
constexpr UINT kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

// The permutations the D3D11 backend requests. The SDK's host code computes the same flags from the
// context flags fsr.cpp sets (DEPTH_INVERTED, low-resolution motion vectors, no HDR, no jitter
// cancellation) and the capabilities it reports (SM 5.1: never FORCE_WAVE64; 32..64 lanes on AMD:
// the Lanczos LUT; fp16 as configured).
std::vector<Key> upscaler_keys(bool lut, bool fp16);
std::vector<Key> fg_keys(bool fp16);  // frame interpolation, then optical flow

// One variant to precompile: a key and the optical flow msad4 switch.
struct Variant {
  Key key;
  bool msad4 = false;
};
// Every variant the backend can ask for on any device: upscaler_keys for LUT on/off x fp16 on/off,
// fg_keys for fp16 on/off, and the optical flow passes again with msad4. Duplicate keys are removed.
std::vector<Variant> all_variants();

}  // namespace aco::fsr::hlsl
