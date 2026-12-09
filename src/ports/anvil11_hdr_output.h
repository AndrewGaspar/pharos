#pragma once

#include <d3d11.h>
#include <dxgi1_6.h>

namespace anvil11::hdr {

// Transport for an already composited linear scRGB image. The renderer supplies the
// physical swapchain and its current buffer separately from the game's private back buffer.
struct Output {
  HMONITOR monitor = nullptr;
  UINT width = 0, height = 0;
  float max_nits = 0;
};

struct Negotiation {
  HRESULT containing = E_PENDING, describe = E_PENDING, check = E_PENDING, set = E_PENDING;
  DXGI_COLOR_SPACE_TYPE display_space = DXGI_COLOR_SPACE_CUSTOM;
  UINT bits = 0, support = 0;
  float max_nits = 0;
};

bool active_hdr_display(const DXGI_OUTPUT_DESC1& display);
bool query_hdr_display(IDXGIOutput* output, DXGI_OUTPUT_DESC1& display);
bool scrgb_buffer(const D3D11_TEXTURE2D_DESC& buffer, UINT width, UINT height);

// A receipt is invalidated on failure. Call again after resize or an output change.
// This helper does not retain the swapchain, output, or either texture.
HRESULT enable_scrgb(IDXGISwapChain* physical, ID3D11Texture2D* buffer, Output& output, Negotiation* report = nullptr);
bool copy_scrgb(ID3D11DeviceContext* context, ID3D11Texture2D* image, ID3D11Texture2D* buffer, const Output& output);

}  // namespace anvil11::hdr
