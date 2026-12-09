#pragma once

namespace aco::kernels {

// Typed views exchange RGBA values even when the texture stores BGRA bytes.
inline constexpr char kColorBlit[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vsmain(uint id : SV_VertexID) {
  V o;
  float2 t = float2((id << 1) & 2, id & 2);
  o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = t;
  return o;
}
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
float4 psmain(V i) : SV_Target { return src.SampleLevel(lin, i.uv, 0); }
)";

}  // namespace aco::kernels
