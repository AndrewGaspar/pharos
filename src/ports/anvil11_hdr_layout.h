#pragma once

namespace anvil11::hdr {

struct Extent {
  unsigned width = 0, height = 0;
  constexpr bool operator==(const Extent&) const = default;
};

struct RenderLayout {
  Extent render, output;
  constexpr bool split() const { return render != output; }
};

inline constexpr Extent kLayoutOutput{1920, 1080};
inline constexpr Extent kLayoutQuality{1280, 720};
inline constexpr Extent kNativeSbsOutput{2 * kLayoutOutput.width, kLayoutOutput.height};

// Only a verified monitor-filling client may turn a native request or the current
// logical-buffer echo into the split. Other requests go through normal native sizing.
constexpr RenderLayout plan_layout(Extent requested, Extent current_render, bool canonical_client) {
  if (canonical_client && (requested == kLayoutOutput || requested == current_render))
    return {kLayoutQuality, kLayoutOutput};
  return {requested, requested};
}

}  // namespace anvil11::hdr
