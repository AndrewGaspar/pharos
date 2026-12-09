#pragma once

#include "ports/anvil11_hdr_stereo.h"

#include <utility>

namespace anvil11::hdr {

// The normal mono frame and a replay frame use the same signed graph logic.
// Keep their taps and transient resource identities together when exchanging them.
struct NativeEyeGraph {
  FrameReceipt frame{};
  uint64_t recorder_serial = 0;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> linear, grade;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> linear_rtv;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> linear_srv, grade_srv, hud_srv;

  void begin(FrameKey key, uintptr_t game_buffer) {
    frame = {};
    frame.key = key;
    frame.game_buffer = game_buffer;
    recorder_serial = 0;
    hud_srv.Reset();
  }

  FramePath qualified_path(FrameKey key, uint64_t serial) const {
    return serial && recorder_serial == serial && frame.key == key ? frame_path(frame, true) : FramePath::stock;
  }

  NativeEyeGraph start_replay() {
    auto left = std::exchange(*this, NativeEyeGraph{});
    begin(left.frame.key, left.frame.game_buffer);
    return left;
  }
};

struct NativeEyePair {
  StereoStamp stamp{};
  StereoContent content = StereoContent::world;
  std::array<FrameReceipt, 2> native{};
  std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> eyes;
  std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> exposed, grade;
  std::array<SdrEyeSnapshot, 2> sdr;
};

}  // namespace anvil11::hdr
