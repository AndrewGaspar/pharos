#include "ports/anvil11_hdr_compose.h"

namespace anvil11::hdr {

FramePath frame_path(const FrameReceipt& frame, bool sc_rgb_output) {
  const auto key = frame.key;
  if (!sc_rgb_output || !key.generation || !frame.game_buffer || frame.final_copy.key != key ||
      frame.final_copy.target != frame.game_buffer)
    return FramePath::stock;
  const auto tone = frame.tone.target, grade = frame.grade.target;
  if (frame.movie == key || !frame.linear_sidecar || !frame.tone.source || !tone || !grade || tone == grade ||
      frame.tone.key != key || frame.grade.key != key || frame.grade_copy.key != key || frame.hud.key != key ||
      frame.grade.source != tone || frame.grade_copy.source != grade || frame.grade_copy.target != tone ||
      !frame.hud.source || frame.hud.target != tone || frame.final_copy.source != tone)
    return FramePath::sdr_paper_white;
  return FramePath::hdr_world;
}

// The graded RGB comes from a code-value UNORM view before the game's HUD composite.
// See docs/ANVIL11_HDR.md for the verified paper-white reference and the bounded highlight extension.
const char kComposeShader[] = R"(
Texture2D<float4> Exposed : register(t0);
Texture2D<float4> Graded : register(t1);
Texture2DMS<float4> Hud : register(t2);
Texture2D<float4> Complete : register(t3);

cbuffer Output : register(b0) {
  float paperWhite;
  float peak;
  float knee;
  float kneeWidth;
};

float3 srgbToLinear(float3 color) {
  return lerp(color / 12.92, pow((color + .055) / 1.055, 2.4), step(.04045, color));
}

float4 composeWorldPixel(int2 xy) {
  float4 grade = Graded.Load(int3(xy, 0));
  float3 linearGrade = srgbToLinear(grade.rgb);
  float3 light = Exposed.Load(int3(xy, 0)).rgb;
  float luminance = dot(max(light, 0), float3(.2126, .7152, .0722));
  if (!(luminance >= 0) || any(light != light)) luminance = 0;
  luminance = min(luminance, 65504.0);
  float distance = max(0, luminance - knee) / kneeWidth;
  float distanceSquared = distance * distance;
  float gain = 1 + (peak / paperWhite - 1) * distanceSquared / (1 + distanceSquared);
  float3 world = linearGrade * gain;

  float4 hud = .5 * (Hud.Load(xy, 0) + Hud.Load(xy, 1));
  if (all(hud == 0)) return float4(world * (paperWhite / 80), grade.a);
  float transparency = 1 - hud.a;
  float3 afterShade = srgbToLinear(grade.rgb * transparency);
  float3 transmission = lerp(transparency.xxx, min(1, afterShade / max(linearGrade, 1e-6)),
                             step(1e-6, linearGrade));
  float3 afterNative = srgbToLinear(saturate(grade.rgb * transparency + hud.rgb));
  float3 emission = max(0, afterNative - afterShade);
  return float4((world * transmission + emission) * (paperWhite / 80), grade.a);
}

float4 composeWorld(float4 position : SV_Position) : SV_Target {
  return composeWorldPixel(int2(position.xy));
}

// Use Unity's live final-copy UV, including its clip transform. Only the
// horizontal axis shrinks in the verified phone mode. Filter composed linear
// colour so scene light and paper-white UI keep their native coverage.
float4 composeUnityAlias(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  uint w, h;
  Graded.GetDimensions(w, h);
  float width = clamp(abs(ddx(uv.x)) * w, 1, 2);
  float left = uv.x * w - 0.5 * width;
  int x = int(floor(left));
  int y = clamp(int(floor(uv.y * h)), 0, int(h) - 1);
  float first = clamp(x + 1 - left, 0, 1);
  float second = min(1, width - first);
  float third = max(0, width - first - second);
  int limit = int(w) - 1;
  float4 total = first * composeWorldPixel(int2(clamp(x, 0, limit), y)) +
                 second * composeWorldPixel(int2(clamp(x + 1, 0, limit), y));
  if (third > 0)
    total += third * composeWorldPixel(int2(clamp(x + 2, 0, limit), y));
  return total / width;
}

float4 paperWhiteOnly(float4 position : SV_Position) : SV_Target {
  float4 stock = Complete.Load(int3(int2(position.xy), 0));
  return float4(srgbToLinear(stock.rgb) * (paperWhite / 80), stock.a);
}
)";

}  // namespace anvil11::hdr
