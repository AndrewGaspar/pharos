#pragma once
#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

namespace aco::fsr {

// FSR 3.1's compute passes (upscaler, frame interpolation, optical flow), built for D3D11 (cs_5_0)
// from the FidelityFX SDK's own HLSL (embedded at build time, cmake/embed_fsr_hlsl.cmake) with the
// process's d3dcompiler_47 (under Proton, Wine's HLSL compiler: the same route as Pharos's other
// kernels, dlss/kernels.cpp). The compile runs on a background thread.
//
// Bindings (resource name -> register) come from the pass's own #define *_BIND_* lines and the
// declarations in the effect's callbacks header, not from reflection data, so they don't depend on
// which reflection chunks the compiler writes.
//
// cs_5_0 has no wave intrinsics: SPD (the pyramids) runs its LDS variant (FFX_SPD_NO_WAVE_OPERATIONS)
// and the optical flow search's two wave reductions are rewritten as group-shared reductions over its
// 64-thread group when the header is served to the compiler (shaders.cpp, patch_optical_flow).

struct Binding {
  std::wstring name;  // the HLSL resource name, e.g. r_input_color_jittered (what the SDK's host code matches)
  uint32_t slot = 0;
};

struct Shader {
  ID3D11ComputeShader* cs = nullptr;  // owned by the cache, lives for the process
  std::vector<Binding> srv, uav, cb;
  std::vector<Binding> srv_buffer, uav_buffer;  // (RW)StructuredBuffer bindings
};

// The effects (Key::effect).
enum : uint32_t { kUpscaler = 0, kFrameInterpolation = 1, kOpticalFlow = 2 };

// One permutation as the SDK's host code asks for it: its effect, its pass (FfxFsr3UpscalerPass,
// FfxFrameInterpolationPass, FfxOpticalflowPass) and its permutation flags (*_SHADER_PERMUTATION_*).
struct Key {
  uint32_t pass = 0, flags = 0, effect = kUpscaler;
  bool operator==(const Key&) const = default;
};

// AMD hardware: the optical flow search uses msad4 (fast there; the SDK's choice for wave64 parts).
void shaders_set_amd(bool amd);

// Queues `keys` for compilation on the background thread (keys already known are skipped). Returns at once.
void shaders_request(ID3D11Device* dev, const std::vector<Key>& keys);
// The compiled shader, or null while it compiles or if it failed (`failed` tells which).
const Shader* shaders_get(Key key, bool* failed = nullptr);
// Compiles `key` on this thread if it isn't known yet (waits if it is being compiled).
const Shader* shaders_get_sync(ID3D11Device* dev, Key key);
// Every requested shader of `effect` (-1: of all effects) is done (compiled or failed).
bool shaders_settled(int effect = -1);
bool shaders_any_failed(int effect = -1);

}  // namespace aco::fsr
