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
// Bar (Odyssey) is a piece of an enemy's health bar; Icon there is art of the shader that also draws the shield. Ring is
// the countdown around a burning enemy's flame, Dot the yellow one on the enemy the player fights.
enum class MarkerRole { Ordinary, Bracket, Logo, Badge, Label, Reticle, Icon, Text, Level, Bar, Ring, Dot };

// Whose depth a UI draw in the world takes, from the draws before it in its pass. The game draws one
// widget after another: an enemy's badge, number, icon, "!", health bar, then a prompt's key plate and its text.
struct MarkerGroup {
  enum class Anchor { None, Label, Icon };
  struct Step {
    Anchor record, read;
    bool skip;
    float mode = 1;  // Odyssey: what the shader does with the draw (scale.w)
  };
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

// What an Odyssey sprite is, by its vertex shader's art in slots 69 (atlas) and 70 (mask). The bow's dot and an
// enemy's shield are the same kind of picture: which it is, the camera says (OdysseyGroup).
inline MarkerRole odyssey_art(bool two_colors, const D3D11_TEXTURE2D_DESC& atlas, const D3D11_TEXTURE2D_DESC& mask) {
  if (two_colors) {
    if (!page(atlas, 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) return MarkerRole::Icon;
    if (page(mask, 128, 128, DXGI_FORMAT_BC7_UNORM)) return MarkerRole::Badge;
    // The ordinary bow draws its left and right spread bars as separate 32x16 sprites.
    return page(mask, 32, 16, DXGI_FORMAT_BC3_UNORM) || page(mask, 32, 32, DXGI_FORMAT_BC7_UNORM) ? MarkerRole::Reticle
                                                                                                  : MarkerRole::Icon;
  }
  const bool bracket = page(atlas, 64, 64, DXGI_FORMAT_BC7_UNORM);
  if ((bracket || page(atlas, 16, 16, DXGI_FORMAT_BC3_UNORM_SRGB)) && page(mask, 128, 128, DXGI_FORMAT_BC1_UNORM))
    return MarkerRole::Logo;
  if (bracket) return MarkerRole::Bracket;
  const bool lost = page(atlas, 16, 16, DXGI_FORMAT_BC1_UNORM) && page(mask, 128, 16, DXGI_FORMAT_BC4_UNORM);  // the red end after a hit
  const bool bar = lost || ((page(atlas, 128, 128, DXGI_FORMAT_BC3_UNORM) || page(atlas, 4, 256, DXGI_FORMAT_BC3_UNORM)) &&
                            (page(mask, 256, 256, DXGI_FORMAT_BC7_UNORM) || page(mask, 512, 512, DXGI_FORMAT_BC4_UNORM)));
  return bar ? MarkerRole::Bar : MarkerRole::Ordinary;
}

// Odyssey's shader for shapes (071ebcc4) also draws HUD panels and menus: only these two are markers.
inline MarkerRole odyssey_shape(const D3D11_TEXTURE2D_DESC& atlas, const D3D11_TEXTURE2D_DESC& mask) {
  if (page(atlas, 512, 64, DXGI_FORMAT_BC7_UNORM) && page(mask, 16, 16, DXGI_FORMAT_BC1_UNORM)) return MarkerRole::Ring;
  if (page(atlas, 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) && page(mask, 32, 32, DXGI_FORMAT_BC7_UNORM)) return MarkerRole::Dot;
  return MarkerRole::Ordinary;
}

// Odyssey's order differs: an enemy's health bar, a captain's name, the shield (two layers), the number; a marker's distance, then its icon.
// So whatever is drawn first in a group finds its depth, and the rest takes that, each part from the one before it. The
// shader hands it on only between parts at the same distance on the icon plane and close together on the screen.
struct OdysseyGroup {
  using Anchor = MarkerGroup::Anchor;
  using Step = MarkerGroup::Step;
  // The shader's modes: on its own (or a location icon's label), the crosshair, a part on the flat HUD, a part in the
  // world, and what lies on the surface under it, whichever marker is near.
  static constexpr float kAlone = 1, kReticle = 2, kHudIcon = 4, kHudText = 5, kPart = 6, kText = 7, kSurface = 8;
  enum class Last { Nothing, Icon, Bar, Badge, Logo, Text } last = Last::Nothing;
  Anchor lead = Anchor::None;  // the buffer with the last part's depth; the next part writes the other one
  bool enemy = false;          // a shield or a flame has been drawn: icons and texts after it may belong to it

  Step part(bool follows, float mode, Last now) {
    const Anchor from = follows ? lead : Anchor::None;
    lead = lead == Anchor::Label ? Anchor::Icon : Anchor::Label;
    last = now;
    return {lead, from, false, mode};
  }
  Step next(MarkerRole role, bool screen) {
    constexpr Step stay{Anchor::None, Anchor::None, true};
    // Neither is part of the chain: the ring only takes the flame's depth, the dot lies on what it covers.
    if (role == MarkerRole::Ring) return !screen && enemy && last == Last::Icon ? Step{Anchor::None, lead, false, kPart} : stay;
    if (role == MarkerRole::Dot) return screen ? stay : Step{Anchor::None, Anchor::None, false, kSurface};
    if (screen) {
      // The bow's sight. Its art is also in the HUD's corners, where the shader leaves it.
      if (role == MarkerRole::Reticle || role == MarkerRole::Badge) return *this = {}, Step{Anchor::None, Anchor::None, false, kReticle};
      if (role == MarkerRole::Icon) return *this = {}, stay;  // health, abilities, quests, menus
      if (role == MarkerRole::Label) return lead == Anchor::None ? stay : Step{Anchor::None, lead, false, kHudText};
      return part(last == Last::Icon, kHudIcon, Last::Icon);  // a tracked thing's icon, or a pointer: arrow, icon
    }
    switch (role) {
      case MarkerRole::Reticle: return stay;  // the sight is on the HUD; in the world this is the map's level shield
      case MarkerRole::Logo: return enemy = false, part(false, kAlone, Last::Logo);
      case MarkerRole::Bracket:
        return last == Last::Logo ? Step{Anchor::None, lead, false, kPart} : Step{Anchor::None, Anchor::None, false, kAlone};
      case MarkerRole::Label:
        return last == Last::Logo ? Step{Anchor::None, lead, false, kAlone} : part(true, kText, Last::Text);
      case MarkerRole::Bar: return enemy = false, part(last == Last::Bar, kPart, Last::Bar);
      case MarkerRole::Badge: {  // a captain's name stands between bar and shield; the text before another enemy's shield is a number
        const bool named = last == Last::Text && !enemy;
        return enemy = true, part(last == Last::Bar || last == Last::Badge || named, kPart, Last::Badge);
      }
      default:
        if (last == Last::Bar) enemy = true;  // a burning enemy has a flame, in five layers, instead of the shield
        return part(enemy || last == Last::Text, kPart, Last::Icon);
    }
  }
};
}  // namespace aco
