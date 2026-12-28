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

// What a UI draw is. Icon and Text (Origins) are the world's other icons, bars and key
// plates, and the ordinary text beside them: Ordinary on the flat HUD. Level (Origins) is the font in an
// enemy's badge: the number, and the "!" of an alerted enemy.
enum class MarkerRole { Ordinary, Bracket, Logo, Badge, Label, Reticle, Icon, Text, Level };

// Whose depth a UI draw in the world takes, from the draws before it in its pass. The game draws one
// widget after another: an enemy's badge, number, icon, "!", health bar, then a prompt's key plate and its text.
struct MarkerGroup {
  enum class Anchor { None, Label, Icon };
  struct Step { Anchor record, read; bool skip; };
  bool label = false;  // the last draw but labels was a logo or badge: a Label reads its depth
  bool badge = false;  // the Label anchor holds a badge: an Icon that belongs to it takes its depth, and any Level
  bool icon = false;   // the last draw but texts was an Icon: a Text beside it takes its depth
  Step next(MarkerRole role) {
    if (role == MarkerRole::Label) return {Anchor::None, Anchor::Label, !label};
    if (role == MarkerRole::Level) return {Anchor::None, Anchor::Label, !label && !badge};
    if (role == MarkerRole::Text) return label = false, Step{Anchor::None, icon ? Anchor::Icon : Anchor::None, false};
    label = role == MarkerRole::Logo || role == MarkerRole::Badge;
    icon = role == MarkerRole::Icon;
    if (label) return badge = role == MarkerRole::Badge, Step{Anchor::Label, Anchor::None, false};
    return {icon ? Anchor::Icon : Anchor::None, icon && badge ? Anchor::Label : Anchor::None, false};
  }
  // Origins' flat HUD, where only the crosshair leaves its plane. A marker whose target is off the screen has no place
  // in the scene, and its parts (arrow, icon, frame, distance) are drawn one by one: each on its own would shift apart.
  static Step next_hud(MarkerRole role) { return {Anchor::None, Anchor::None, role != MarkerRole::Reticle}; }
};
}  // namespace aco
