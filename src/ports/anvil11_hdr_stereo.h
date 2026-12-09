#pragma once

#include "ports/anvil11_hdr_compose.h"
#include "ports/anvil11_hdr_output.h"

#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace anvil11::hdr {

struct StereoStamp {
  IDXGISwapChain* chain = nullptr;  // Identity only. The Present owner retains the chain.
  FrameKey carrier{};
  uint64_t render_serial = 0;

  bool operator==(const StereoStamp&) const = default;
};

enum class OpticalEye { left, right };
enum class StereoContent { world, flat_paper_white };

struct SdrEyeSnapshot {
  StereoStamp stamp{};
  OpticalEye eye = OpticalEye::left;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
};

// Capture the complete logical eye before the replay changes the shared RGBA8 target.
SdrEyeSnapshot snapshot_sdr_eye(ID3D11DeviceContext* context, StereoStamp stamp, OpticalEye eye,
                                ID3D11Texture2D* logical, UINT width, UINT height);

struct StereoEyeImage {
  StereoStamp stamp;
  OpticalEye eye;
  FrameReceipt native;
  ID3D11Texture2D* image;  // Final composited eye in linear scRGB (1.0 = 80 nits).
  const SdrEyeSnapshot* sdr = nullptr;
};

struct StereoPresent {
  StereoStamp stamp;
  StereoContent content;
  uint64_t present_seq = 0;
  UINT eye_width = 0, height = 0;
  bool swapped = false;
  bool movie = false;
  bool capture_requested = false;
  // Exact tightly packed little-endian FP16 RGBA in optical left, optical right,
  // carrier order. The optional holds all three images only after a successful Present.
  std::optional<std::array<std::vector<uint8_t>, 3>> images;
  std::optional<std::array<std::vector<uint8_t>, 2>> sdr_images;
};

// One transaction per outer Present, serialized by its owner. The caller acquires
// the current driver buffer with the original GetBuffer and supplies the current
// scRGB negotiation. Clearing the owner/epoch or probe clears any staged pair.
class StereoPair {
 public:
  bool prepare(bool opted_in, ID3D11DeviceContext* context, ID3D11Texture2D* physical,
               const Output& output, StereoStamp stamp, StereoContent content, const StereoEyeImage& left,
               const StereoEyeImage* right, bool swapped, bool capture);
  std::optional<StereoPresent> submitted(ID3D11DeviceContext* context, StereoStamp stamp, uint64_t present_seq,
                                        UINT flags, bool full_image, HRESULT result);
  void invalidate();

 private:
  struct Pending {
    ID3D11DeviceContext* context = nullptr;
    StereoPresent record;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> staging;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> sdr_staging;
  };
  std::optional<Pending> pending_;
  StereoStamp last_presented_;
  uint64_t last_present_seq_ = 0;
};

}  // namespace anvil11::hdr
