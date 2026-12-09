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

bool active_hdr_display(const DXGI_OUTPUT_DESC1& display);
bool scrgb_buffer(const D3D11_TEXTURE2D_DESC& buffer, UINT width, UINT height);

// A receipt is invalidated on failure. Call again after resize or an output change.
// This helper does not retain the swapchain, output, or either texture.
HRESULT enable_scrgb(IDXGISwapChain* physical, ID3D11Texture2D* buffer, Output& output);
bool copy_scrgb(ID3D11DeviceContext* context, ID3D11Texture2D* image, ID3D11Texture2D* buffer, const Output& output);

}  // namespace anvil11::hdr
