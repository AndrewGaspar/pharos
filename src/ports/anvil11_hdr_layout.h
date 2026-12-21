#pragma once

#include <cstdint>
#include <string_view>

namespace anvil11::hdr {

struct Extent {
  unsigned width = 0, height = 0;
  constexpr bool operator==(const Extent&) const = default;
};

struct RenderLayout {
  Extent render, output;
  constexpr bool operator==(const RenderLayout&) const = default;
  constexpr bool split() const { return render != output; }
};

inline constexpr Extent kLayoutOutput{1920, 1080};
inline constexpr Extent kLayoutQuality{1280, 720};
inline constexpr RenderLayout kCanonicalSrLayout{kLayoutQuality, kLayoutOutput};
inline constexpr RenderLayout kGaslightPhoneSrLayout{{1912, 880}, {2868, 1320}};
static_assert(kGaslightPhoneSrLayout.render.width * 3 == kGaslightPhoneSrLayout.output.width * 2 &&
              kGaslightPhoneSrLayout.render.height * 3 == kGaslightPhoneSrLayout.output.height * 2);

// Both ports support the canonical route. Only Gaslight can select the
// exact native phone pair, after checking the owning stream or lab.
constexpr RenderLayout stream_sr_layout(Extent monitor, unsigned hz, bool gaslight_phone) {
  if (monitor == kLayoutOutput && (hz == 60 || hz == 120)) return kCanonicalSrLayout;
  if (gaslight_phone && monitor == kGaslightPhoneSrLayout.output && hz == 120)
    return kGaslightPhoneSrLayout;
  return {};
}
inline constexpr Extent kNativeSbsOutput{2 * kLayoutOutput.width, kLayoutOutput.height};

// Games may start with a known single-eye placeholder or echo the native stream extent.
// For a live pair, only the canonical eye and full-width carrier qualify.
constexpr Extent headless_eye_extent(Extent requested, Extent monitor, Extent placeholder = {}) {
  if (monitor != kNativeSbsOutput) return {};
  if (requested == kLayoutOutput || requested == kNativeSbsOutput) return kLayoutOutput;
  if (placeholder.width && placeholder.height && requested == placeholder) return placeholder;
  return {};
}

// The native phone profile keeps one logical and physical image at the
// validated landscape output. Before mapping, allow only the title's
// witnessed bootstrap size or its canonical saved 1080p mode.
constexpr Extent mono_stream_extent(Extent requested, Extent monitor, bool startup, Extent placeholder = {}) {
  const auto w = std::uint64_t(monitor.width), h = std::uint64_t(monitor.height);
  if (h < 720 || h > 2160 || w > 3840 || (w & 1) || (h & 1) || w * 9 < h * 16 || w * 4 > h * 9)
    return {};
  if (requested == monitor) return requested;
  if (startup && (requested == kLayoutOutput || (placeholder.width && placeholder.height && requested == placeholder)))
    return requested;
  return {};
}

// A local HDR monitor (`[hdr] desktop`): any size a D3D11 FP16 flip chain can hold. After
// startup the game's buffer must equal the monitor-filling client. Before then its bootstrap
// surface may be any size up to the monitor (Syndicate 1600x900, Unity 1280x720 or the saved mode).
constexpr Extent desktop_extent(Extent requested, Extent monitor, bool startup) {
  if (monitor.width < 640 || monitor.height < 360 || monitor.width > 16384 || monitor.height > 16384) return {};
  if (requested == monitor) return requested;
  if (startup && requested.width >= 64 && requested.height >= 64 && requested.width <= monitor.width &&
      requested.height <= monitor.height)
    return requested;
  return {};
}

// Only a verified monitor-filling client may turn a native request or the current
// logical-buffer echo into the split. Other requests go through normal native sizing.
constexpr RenderLayout plan_layout(Extent requested, Extent current_render, bool canonical_client) {
  if (canonical_client && (requested == kLayoutOutput || requested == current_render))
    return kCanonicalSrLayout;
  return {requested, requested};
}

// After a verified native stream settles, only the engine's explicit Quality
// request may enter the split. Keep a committed split on a client-size echo
// until the game accepts the native fallback mode.
// Unity's reshaped mode list (profile().mode_shape) shows some render sizes at a neighbouring shape;
// the game may resize to that shown size before its client-size resize. `shown` accepts it as well.
constexpr bool stream_sr_split(RenderLayout mode, Extent requested, bool split, bool quality_requested,
                               bool signed_echo = false, Extent shown = {}) {
  const bool render = requested == mode.render || (shown.width && shown.height && requested == shown);
  return mode.split() && ((render && (split || quality_requested)) ||
                          (requested == mode.output && quality_requested && (split || signed_echo)));
}

constexpr bool stream_fg_mode(RenderLayout layout, int multiplier, bool hudless) {
  return layout == kCanonicalSrLayout && multiplier == 2 && hudless;
}

// The inline FG presenter already spaces the two physical submissions. On the
// mono HDR stream, ordinary NVAPI low-latency sleep can add 51 ms per pair.
constexpr bool stream_fg_cpu_pacing(bool generating, std::string_view mode, std::string_view limiter) {
  return generating && mode == "on" && (limiter == "auto" || limiter == "cpu");
}

// An accepted display mode may briefly report native client dimensions while
// Settings::Apply is still busy. Give that one attempt time to resize.
struct StreamSrRequest {
  static constexpr uint64_t timeout = 180;
  uint64_t deadline = 0;
  unsigned accepted_hz = 0;  // Rate sent to Settings::Apply for this request.

  constexpr void begin(uint64_t frame) { *this = {frame + timeout, 0}; }
  constexpr bool waiting(uint64_t frame) const { return deadline && frame < deadline; }
  constexpr bool expired(uint64_t frame) const { return deadline && frame >= deadline; }
  constexpr bool accepts_echo(uint64_t frame, unsigned display_hz) const {
    return display_hz && accepted_hz == display_hz && waiting(frame);
  }
};

}  // namespace anvil11::hdr
