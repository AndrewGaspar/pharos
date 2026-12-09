#pragma once

#include <cstdint>

namespace anvil11::hdr {

enum class HudPath { none, output_mirror, spatial_native };

constexpr const char* hud_name(HudPath path) {
  if (path == HudPath::output_mirror) return "output_mirror";
  if (path == HudPath::spatial_native) return "spatial_native";
  return "none";
}

struct FrameKey {
  uint64_t generation = 0, frame = 0;
  bool operator==(const FrameKey&) const = default;
};

struct DrawReceipt {
  FrameKey key;
  uintptr_t source = 0, target = 0;
};

struct FrameReceipt {
  FrameKey key, movie;
  uintptr_t game_buffer = 0, linear_sidecar = 0;
  DrawReceipt tone, grade, grade_copy, hud, final_copy;
};

enum class FramePath { stock, sdr_paper_white, hdr_world };

// Texture and draw-layout signatures are validated when recording each receipt.
// A previous-frame receipt or an invalid physical output never authorizes a world transform.
FramePath frame_path(const FrameReceipt& frame, bool sc_rgb_output);

extern const char kComposeShader[];

}  // namespace anvil11::hdr
