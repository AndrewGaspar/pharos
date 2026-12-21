#pragma once

// The HDR highlight curve: the only copy. The mono, native-eye, Unity alias, HDR SR and HDR FG shaders
// all include this function (docs/ANVIL11_HDR.md, "The highlight curve").
//
// The game's tone map ends in a per-channel shoulder, light / (0.977 light + 1.466), then its film LUT.
// The finished SDR grade stays the base, so the LUT's tint, contrast and shadows carry over. The gain
// hands back the range that the shoulder removed, following the exposed light:
//   gain(x) = 1 + (peakRatio - 1) * x / (x + 2.5 peakRatio) * x^2 / (x^2 + 1)
// - x / (x + 2.5 peakRatio) approaches peak asymptotically: no knee, and similar mid-tones on any peak.
//   2.5 is HIGHLIGHT_ROLLOFF: [hdr] highlights = strong 1.5 | standard 2.5 | soft 4.
// - x^2 / (x^2 + 1) keeps the grade where the game barely compresses (light below about 0.5).
// x is the exposed luminance in the mid-tones and moves to each channel's own light in the highlights
// (half way at luminance 2). That gives back the chroma which the per-channel shoulder bleached.
// Each channel's gain is within [1, peakRatio], so no output exceeds peak; peakRatio 1 is the SDR image.
#define ANVIL11_HDR_CURVE_HLSL R"(
#ifndef HIGHLIGHT_ROLLOFF
#define HIGHLIGHT_ROLLOFF 2.5
#endif
#ifndef HUD_SCALE  // the HUD's white over paper white: [hdr] hud_white
#define HUD_SCALE 1.0
#endif
float3 highlightGain(float3 light, float peakRatio) {
  if (any(light != light)) light = 0;
  light = clamp(light, 0, 65504.0);
  float luma = dot(light, float3(.2126, .7152, .0722));
  if (!(luma > 1e-4)) return 1;
  float squared = luma * luma;
  float3 x = luma * pow(max(light / luma, 1e-3), squared / (squared + 4));
  float3 weight = x / (x + HIGHLIGHT_ROLLOFF * peakRatio) * (x * x / (x * x + 1));
  return 1 + (peakRatio - 1) * weight;
}
)"
