#pragma once

#include <d3d11.h>

namespace anvil11::hdr::hud {

// Unity r106 and Syndicate r32 clear and draw with this array view of its sole color subresource.
constexpr bool native_color_array_view(const D3D11_TEXTURE2D_DESC& texture,
                                       const D3D11_RENDER_TARGET_VIEW_DESC& view,
                                       UINT render_width, UINT render_height) {
  return texture.Format == DXGI_FORMAT_R8G8B8A8_UNORM && view.Format == texture.Format &&
         texture.Width == render_width && texture.Height == render_height &&
         texture.MipLevels == 1 && texture.ArraySize == 1 && texture.SampleDesc.Count == 2 &&
         texture.SampleDesc.Quality == 0 && texture.Usage == D3D11_USAGE_DEFAULT &&
         view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY &&
         view.Texture2DMSArray.FirstArraySlice == 0 && view.Texture2DMSArray.ArraySize == 1;
}

}  // namespace anvil11::hdr::hud
