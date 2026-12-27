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

// A draw with the edge shader 8495d24f that is a real screen-edge arrow. Origins also draws HUD bars and
// glows with it, from single-channel masks: those stay on the HUD.
inline bool marker_arrow(const D3D11_TEXTURE2D_DESC& atlas) {
  return !title::origins || atlas.Format != DXGI_FORMAT_BC4_UNORM;
}

// Whether a badge or a label's background (background) keeps its depth for the text drawn after it.
// Sprites sample the texture in the next slot (mask). The plain shader doesn't: under a badge that
// slot holds whatever the previous UI draw left there, so Origins ignores it.
inline bool marker_leads_text(bool badge, bool background, const D3D11_TEXTURE2D_DESC& mask) {
  if (badge && (title::origins || page(mask, 512, 512, DXGI_FORMAT_BC1_UNORM))) return true;
  return (badge || background) && page(mask, 128, 128, DXGI_FORMAT_BC1_UNORM);
}

// What a UI draw is. On the flat HUD a Badge stays with its number, where a Bracket or Logo follows the
// screen-edge arrow drawn before it. Icon and Text (Origins) are the world's other icons, bars and key
// plates, and the ordinary text beside them: Ordinary on the flat HUD.
enum class MarkerRole { Ordinary, Edge, EdgeText, Bracket, Logo, Badge, Label, Reticle, Icon, Text };

// Whose depth a UI draw in the world takes, from the draws before it in its pass. The game draws one
// widget after another: an enemy's badge, number, health bar, then a prompt's key plate and its text.
struct MarkerGroup {
  enum class Anchor { None, Label, Icon };
  struct Step { Anchor record, read; bool skip; };
  bool label = false;  // the last draw but labels was a logo or badge: a Label reads its depth
  bool badge = false;  // the Label anchor holds a badge: an Icon that belongs to it takes its depth
  bool icon = false;   // the last draw but texts was an Icon: a Text beside it takes its depth
  Step next(MarkerRole role) {
    if (role == MarkerRole::Label) return {Anchor::None, Anchor::Label, !label};
    if (role == MarkerRole::Text) return label = false, Step{Anchor::None, icon ? Anchor::Icon : Anchor::None, false};
    label = role == MarkerRole::Logo || role == MarkerRole::Badge;
    icon = role == MarkerRole::Icon;
    if (label) return badge = role == MarkerRole::Badge, Step{Anchor::Label, Anchor::None, false};
    return {icon ? Anchor::Icon : Anchor::None, icon && badge ? Anchor::Label : Anchor::None, false};
  }
  // Origins' flat HUD, where the game places everything but the crosshair and a screen-edge arrow. The ring
  // drawn after an arrow moves too, and text in the edge font takes the arrow's depth if it is beside it (the
  // shader leaves other text there on the HUD). The game draws the text before or after the ring.
  bool arrow = false;  // the last draw but such text was an arrow
  Step next_hud(MarkerRole role) {
    if (role == MarkerRole::EdgeText) return {Anchor::None, icon ? Anchor::Icon : Anchor::None, false};
    const bool ring = arrow && (role == MarkerRole::Bracket || role == MarkerRole::Logo);
    arrow = role == MarkerRole::Edge;
    if (arrow) return icon = true, Step{Anchor::Icon, Anchor::None, false};
    return {Anchor::None, Anchor::None, !ring && role != MarkerRole::Reticle};
  }
};
}  // namespace aco
