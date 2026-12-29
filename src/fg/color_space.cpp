#include "fg/color_space.h"

#include <wrl/client.h>

#include "core/hook.h"
#include "core/vtidx.h"

namespace aco::fg_color {
using Microsoft::WRL::ComPtr;
namespace {
// DXGI exposes no swapchain color-space getter. Private data follows the chain's
// COM identity and lifetime, including QueryInterface and multiple live chains.
constexpr GUID color_key{0x114f87ad,0xab87,0x4ecd,{0x9f,0x18,0x16,0xd0,0x82,0x05,0x68,0xf3}};

HRESULT STDMETHODCALLTYPE set_space(IDXGISwapChain3* chain, DXGI_COLOR_SPACE_TYPE value) {
  auto hr = orig<decltype(set_space)>(chain, vt::SwapChain3_SetColorSpace1)(chain, value);
  if (SUCCEEDED(hr)) chain->SetPrivateData(color_key, sizeof(value), &value);
  return hr;
}
} // namespace

void watch(IDXGISwapChain* chain) {
  ComPtr<IDXGISwapChain3> sc3;
  if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc3))))
    hook_vtable(sc3.Get(), vt::SwapChain3_SetColorSpace1, reinterpret_cast<void*>(set_space));
}

DXGI_COLOR_SPACE_TYPE space(IDXGISwapChain* chain, DXGI_FORMAT format) {
  DXGI_COLOR_SPACE_TYPE cs;
  UINT bytes = sizeof(cs);
  if (SUCCEEDED(chain->GetPrivateData(color_key, &bytes, &cs)) && bytes == sizeof(cs)) return cs;
  // DXGI defaults to linear scRGB for FP16, sRGB for integer swapchains (including RGB10).
  return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

bool is_hdr(DXGI_COLOR_SPACE_TYPE cs) {
  return cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 || cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
         cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020;
}

bool needs_pq(DXGI_COLOR_SPACE_TYPE cs, DXGI_FORMAT format) {
  return format == DXGI_FORMAT_R16G16B16A16_FLOAT && cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
}

bool supported(DXGI_COLOR_SPACE_TYPE cs, DXGI_FORMAT format) {
  return !is_hdr(cs) || needs_pq(cs, format) ||
         (cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && format == DXGI_FORMAT_R10G10B10A2_UNORM);
}
} // namespace aco::fg_color
