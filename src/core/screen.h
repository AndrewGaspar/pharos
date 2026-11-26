#pragma once
#include <d3d11.h>

#include <atomic>
#include <string>

#include "core/shaders.h"

namespace aco {

// Which screen the game is on (Odyssey only; inert in Pharos), for the phone's touch layout
// (Quiver design/TOUCH-SDK.md §4, §9.3). Recognised from draw signatures noted in UI-classed draws
// (shader hashes plus the sizes and formats of the textures at t69/t70), combined at Present into
// one context string sent with quiver_touch_context:
//   confirm | map | map,map_card | menu | tour_info | explore | explore,tour_card |
//   explore,info_card | ikaros | photo,photo_compose | photo,photo_edit | meditate | dialog | loading
// docs/TOUCH.md lists the signatures and how each was established. Runs while a Quiver SDK
// channel is connected or in the lab; `quiver lab call <i> screen [census]` reports it.
void screen_init();
// From ctxhooks' draw path, for draws whose pixel shader is one of the classes screen_wants().
inline bool screen_wants(ShaderClass c) {
  return c == ShaderClass::UiSprite || c == ShaderClass::UiScreen || c == ShaderClass::UIComposite;
}
void screen_note_draw(ID3D11DeviceContext* ctx, ShaderClass c);
// `screen census`: every draw of one frame is noted (lab diagnosis of new screens).
extern std::atomic<bool> g_screen_census;
inline bool screen_census() { return g_screen_census.load(std::memory_order_relaxed); }
void screen_note_scene();  // depth linearisation ran (the 3D world is being rendered)
void screen_on_present();
// A module that knows more than the draw signatures refines the context before it is sent (Aegis's
// dialogue cards: `dialog,dialog_cards` or `dialog,dialog_game`, docs/TOUCH.md). Called at Present
// with the detected context; returns the one to send. One filter; nullptr removes it.
using ScreenContextFilter = std::string (*)(const std::string& detected);
void screen_set_context_filter(ScreenContextFilter fn);
// Aegis has just held M for the phone's Meditate button (`dt.meditate`, world/walk_to.cpp). The
// meditation that follows is a sky shot without the HUD and without any UI, which the signatures
// alone read as `dialog`; it reads `meditate` instead (docs/TOUCH.md, "Meditation").
void screen_expect_meditation();

} // namespace aco
