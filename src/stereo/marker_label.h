#pragma once
#include <d3d11.h>
#include "core/d3d11_title.h"

namespace aco {
inline bool page(const D3D11_TEXTURE2D_DESC& d, UINT w, UINT h, DXGI_FORMAT fmt) {
  return d.Width == w && d.Height == h && d.Format == fmt;
}

// The enemy level badge: two plain 128x128 layers, then its number (vertex shader f4b81a7a).
inline bool marker_badge(bool plain, const D3D11_TEXTURE2D_DESC& atlas) {
  return plain && page(atlas, 128, 128, DXGI_FORMAT_BC3_UNORM);
}

// Whether a badge or a label's background (background) keeps its depth for the text drawn after it.
// Sprites sample the texture in the next slot (mask). The plain shader doesn't: under a badge that
// slot holds whatever the previous UI draw left there, so Origins ignores it.
inline bool marker_leads_text(bool badge, bool background, const D3D11_TEXTURE2D_DESC& mask) {
  if (badge && (title::origins || page(mask, 512, 512, DXGI_FORMAT_BC1_UNORM))) return true;
  return (badge || background) && page(mask, 128, 128, DXGI_FORMAT_BC1_UNORM);
}
}  // namespace aco
