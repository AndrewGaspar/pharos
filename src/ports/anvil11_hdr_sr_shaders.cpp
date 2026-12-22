#include "ports/anvil11_hdr_sr_shaders.h"

#include "ports/anvil11_hdr_curve.h"

#include <cmath>
#include <limits>

namespace anvil11::hdr {

bool valid_sr_shader_params(const SrShaderParams& p) {
  constexpr uint32_t kMaxD3D11TextureAxis = 16384;
  constexpr double kMaxFp16 = 65504;
  if (!p.input_width || !p.input_height || p.output_width < p.input_width || p.output_height < p.input_height ||
      p.output_width > kMaxD3D11TextureAxis || p.output_height > kMaxD3D11TextureAxis ||
      !(std::abs(p.render_offset_x) <= kMaxD3D11TextureAxis) ||
      !(std::abs(p.render_offset_y) <= kMaxD3D11TextureAxis))
    return false;
  return std::isfinite(p.paper_white_nits) && std::isfinite(p.peak_nits) &&
         p.paper_white_nits >= std::numeric_limits<float>::min() && p.peak_nits >= p.paper_white_nits &&
         p.peak_nits <= 80 * kMaxFp16 && double(p.peak_nits) / double(p.paper_white_nits) <= kMaxFp16;
}

// Normalized linear Rec.709 until the caller's negotiated scRGB presentation boundary.
const char kSrSceneShaders[] = ANVIL11_HDR_CURVE_HLSL R"(
Texture2D<float4> ExposedScene : register(t0);
Texture2D<float4> NativeGrade : register(t1);  // Raw code values through a UNORM view.
Texture2D<float4> SceneForSr : register(t2);   // Exact same FP16 pixels given to HDR SR.
Texture2D<float4> OutputFromSr : register(t3);
Texture2D<float4> GainGuide : register(t4);
Texture2DMS<float4> OutputHud : register(t5);

cbuffer Frame : register(b0) {
  uint2 InputExtent;
  uint2 OutputExtent;
  float2 RenderPixelOffset;  // Agreed sample origin; zero for the offline oracle.
  float PaperWhiteNits;
  float PeakNits;
  float HudScale;
  float3 FrameUnused;
};

float3 decodeSrgb(float3 code) {
  return lerp(code / 12.92, pow((code + 0.055) / 1.055, 2.4), step(0.04045, code));
}

float3 encodeSrgb(float3 light) {
  return lerp(12.92 * light, 1.055 * pow(light, 1.0 / 2.4) - 0.055, step(0.0031308, light));
}

float4 prefilter(float4 position : SV_Position) : SV_Target {
  int3 xy = int3(int2(position.xy), 0);
  float4 sdr = NativeGrade.Load(xy);
  return float4(decodeSrgb(sdr.rgb) * highlightGain(ExposedScene.Load(xy).rgb, PeakNits / PaperWhiteNits), sdr.a);
}

float4 prepareGainGuide(float4 position : SV_Position) : SV_Target {
  float2 source = position.xy * (float2(InputExtent) / float2(OutputExtent)) - 0.5 + RenderPixelOffset;
  int2 anchor = int2(floor(source));
  float2 f = frac(source);
  float3 denominator = 0;
  float3 numerator = 0;
  [unroll] for (int y = 0; y < 2; ++y) {
    [unroll] for (int x = 0; x < 2; ++x) {
      int2 xy = clamp(anchor + int2(x, y), int2(0, 0), int2(InputExtent) - 1);
      float factor = (x ? f.x : (1 - f.x)) * (y ? f.y : (1 - f.y));
      numerator += SceneForSr.Load(int3(xy, 0)).rgb * factor;
      denominator += decodeSrgb(NativeGrade.Load(int3(xy, 0)).rgb) * factor;
    }
  }
  // RGB ratios are used only to recover the SDR reference for the HUD. They never colour the SR scene.
  float3 guide = clamp(numerator / max(denominator, 1e-6), 1.0, PeakNits / PaperWhiteNits);
  return float4(lerp(1.0.xxx, guide, step(1e-6, denominator)), 1.0);
}

float4 composeHud(float4 hdr, float3 guide, float4 ui) {
  if (all(ui == 0)) return hdr;  // Preserve finite normalized HDR values exactly with no visible HUD.
  float3 base = saturate(hdr.rgb / max(guide, 1.0));
  float3 retainedCode = encodeSrgb(base) * (1.0 - ui.a);
  float3 d = decodeSrgb(retainedCode);
  float3 n = decodeSrgb(saturate(retainedCode + ui.rgb));
  float3 t = lerp((1.0 - ui.a).xxx, min(1.0, d / max(base, 1e-6)), step(1e-6, base));
  // n = d (the scene through the HUD) + the HUD's own light; only that light follows HudScale.
  return float4(n + (hdr.rgb - base) * t + (n - d) * (HudScale - 1.0), hdr.a);
}

float4 outputHudAt(int2 xy) {
  return 0.5 * (OutputHud.Load(xy, 0) + OutputHud.Load(xy, 1));
}

float4 spatialHudAt(float4 position) {
  float2 source = position.xy * (float2(InputExtent) / float2(OutputExtent)) - 0.5;
  int2 anchor = int2(floor(source));
  float2 f = frac(source);
  float4 ui = 0;
  [unroll] for (int y = 0; y < 2; ++y) {
    [unroll] for (int x = 0; x < 2; ++x) {
      int2 at = clamp(anchor + int2(x, y), int2(0, 0), int2(InputExtent) - 1);
      float weight = (x ? f.x : (1 - f.x)) * (y ? f.y : (1 - f.y));
      ui += 0.5 * (OutputHud.Load(at, 0) + OutputHud.Load(at, 1)) * weight;
    }
  }
  return ui;
}

float4 composeAt(float4 position, float4 ui) {
  int3 at = int3(int2(position.xy), 0);
  return composeHud(OutputFromSr.Load(at), GainGuide.Load(at).rgb, ui);
}

float4 composeOutput(float4 position : SV_Position) : SV_Target {
  return composeAt(position, outputHudAt(int2(position.xy)));
}

float4 composeSpatialHud(float4 position : SV_Position) : SV_Target {
  return composeAt(position, spatialHudAt(position));
}

float4 toScRgb(float4 value) { return float4(value.rgb * (PaperWhiteNits / 80.0), value.a); }

float4 presentOutput(float4 position : SV_Position) : SV_Target { return toScRgb(composeOutput(position)); }
float4 presentSpatialHud(float4 position : SV_Position) : SV_Target { return toScRgb(composeSpatialHud(position)); }

// A game filter works on display code values. The sRGB curve simply continues above 1, so its mixes,
// shifts and warps keep the highlights.
float4 encodeForFilter(float4 position : SV_Position) : SV_Target {
  float4 scene = OutputFromSr.Load(int3(int2(position.xy), 0));
  return float4(encodeSrgb(max(scene.rgb, 0)), scene.a);
}

float4 decodeFiltered(float4 position : SV_Position) : SV_Target {
  float4 code = OutputFromSr.Load(int3(int2(position.xy), 0));
  return float4(min(decodeSrgb(max(code.rgb, 0)), PeakNits / PaperWhiteNits), code.a);
}

float4 worldScRgb(float4 position : SV_Position) : SV_Target {
  return toScRgb(OutputFromSr.Load(int3(int2(position.xy), 0)));
}

float4 generatedAt(float4 position, float4 ui) {
  int3 at = int3(int2(position.xy), 0);
  float4 scene = OutputFromSr.Load(at);
  if (all(ui == 0)) return scene;
  float4 relative = float4(scene.rgb * (80.0 / PaperWhiteNits), scene.a);
  return toScRgb(composeHud(relative, GainGuide.Load(at).rgb, ui));
}

float4 generatedScRgb(float4 position : SV_Position) : SV_Target {
  return generatedAt(position, outputHudAt(int2(position.xy)));
}

float4 generatedSpatialHud(float4 position : SV_Position) : SV_Target {
  return generatedAt(position, spatialHudAt(position));
}
)";

}  // namespace anvil11::hdr
