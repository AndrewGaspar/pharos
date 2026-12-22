#pragma once

namespace anvil11::hdr {

inline constexpr char kVertex[] = R"(
float4 fullScreenVS(uint i : SV_VertexID) : SV_Position {
  float2 uv = float2((i << 1) & 2, i & 2);
  return float4(uv * float2(2,-2) + float2(-1,1), 0, 1);
}
)";

// The same triangle with the texture coordinates that the game's full-screen shaders read.
inline constexpr char kFilterVertex[] = R"(
void filterVS(uint i : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD0) {
  uv = float2((i << 1) & 2, i & 2);
  position = float4(uv * float2(2,-2) + float2(-1,1), 0, 1);
}
)";

inline constexpr char kScaleShader[] = R"(
cbuffer FallbackSize : register(b1) { float2 outputSize; };
SamplerState clampSampler : register(s0);
float4 stockScaled(float4 position : SV_Position) : SV_Target {
  return Complete.SampleLevel(clampSampler, position.xy / outputSize, 0);
}
float4 paperWhiteScaled(float4 position : SV_Position) : SV_Target {
  float4 stock = stockScaled(position);
  return float4(srgbToLinear(stock.rgb) * (paperWhite / 80), stock.a);
}
)";

inline constexpr char kWideMonoShader[] = R"(
Texture2D<float4> Eye : register(t0);
float4 main(float4 position : SV_Position) : SV_Target {
  return Eye.Load(int3(uint(position.x) / 2, uint(position.y), 0));
}
)";

inline constexpr char kStreamMonoShader[] = R"(
Texture2D<float4> Eye : register(t0);
float4 main(float4 position : SV_Position) : SV_Target {
  uint width, height;
  Eye.GetDimensions(width, height);
  uint2 eyePixel = uint2(uint(position.x) % 1920, uint(position.y));
  return Eye.Load(int3(eyePixel * uint2(width, height) / uint2(1920, 1080), 0));
}
)";

}  // namespace anvil11::hdr
