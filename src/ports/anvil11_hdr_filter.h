#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

#include "ports/anvil11_hdr_compose.h"
#include "ports/anvil11_hdr_layout.h"

namespace anvil11::hdr {

// Full-screen filters between the grade and the HUD (docs/ANVIL11_HDR.md, "Full-screen filters"):
// Syndicate's eagle vision, Unity's map and its cross-fade. The game draws them back and forth between
// the graded image and the tone-map target, in place of the plain copy or after it. HDR DLSS runs on the
// unfiltered scene. The same pixel shaders then run again at the output's size on the result, in display
// code values that continue above 1.
struct SceneFilter {
  uint64_t shader;
  UINT mask_slot;      // its second input; 0: none
  DXGI_FORMAT mask_format;
  bool mask_full;      // of the scene's size
  UINT constant_size;  // of the buffer in slot b5
  bool highlights;     // false: a full-screen interface scene that stays at paper white
  const char* name;
  bool clamps;         // the game's shader clamps to 1: use kFadeFilter
};

// The game's cross-fade to a stored picture, without its clamp.
extern const char kFadeFilter[];

const SceneFilter* scene_filter(uint64_t pixel_shader);

// What one filter draw had bound, kept until the frame is composed.
class FilterDraw {
 public:
  // At the game's draw. False when the bindings aren't the known ones: the caller keeps its fallback.
  bool capture(ID3D11Device* device, ID3D11DeviceContext* context, const SceneFilter& filter,
               ID3D11PixelShader* shader, Extent scene);
  // Binds everything but the scene in t0. The caller owns the render target, viewport and draw.
  void bind(ID3D11DeviceContext* context) const;

 private:
  static constexpr UINT kSamplers = 13;
  const SceneFilter* filter_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> shader_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> mask_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mask_srv_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
  std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, kSamplers> samplers_;
};

// One frame's filters in draw order.
struct FilterChain {
  static constexpr UINT kMost = 3;
  FrameKey key{};
  std::array<FilterDraw, kMost> draws;
  UINT count = 0;
  bool flat = false;     // contains an interface scene
  bool unknown = false;  // contains a draw that can't be repeated: the filters stay baked into the grade
  uintptr_t head = 0;    // the texture that holds the current image
  Microsoft::WRL::ComPtr<ID3D11Texture2D> grade;  // before the first filter
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> grade_srv;

  void begin(FrameKey frame, uintptr_t graded) {
    key = frame;
    head = graded;
    count = 0;
    flat = unknown = false;
  }
  bool active(FrameKey frame) const { return key == frame && count && !unknown; }
  bool interface_scene(FrameKey frame) const { return key == frame && flat; }
};

// A private copy of a single-sample texture, reallocated when its shape changes.
bool copy_texture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source,
                  Microsoft::WRL::ComPtr<ID3D11Texture2D>& copy,
                  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& view);

}  // namespace anvil11::hdr
