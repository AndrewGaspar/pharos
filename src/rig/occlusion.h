#pragma once

#include <cstdint>

struct ID3D11ComputeShader;
struct ID3D11DeviceContext;

namespace aco::rig {
// Origins SSBCAOPass. Its native shader never reads SSBCCommon[7].
inline constexpr uint64_t occlusion_shader_hash = 0x3994020439f3bec2ULL;
inline constexpr uint32_t occlusion_tag = 0x5054414fu;

void dispatch_occlusion(ID3D11DeviceContext* ctx, ID3D11ComputeShader* native, unsigned x, unsigned y, unsigned z);
}  // namespace aco::rig
