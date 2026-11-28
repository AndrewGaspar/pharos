#pragma once
#include <d3d11.h>
#include <dxgi.h>

namespace aco {

// Odyssey's in-world HUD for a phone (direction C; [touch] hud=aegis, the default; docs/TOUCH.md,
// "The HUD"). While a phone whose viewport says `items` is in the world (context explore), Aegis
// draws its own HUD (ui/hud.h) and hides the game's compass and tour panel:
//
// - What it reads (the game's UI thread, ACOdyssey.exe 1.5.6): HUDCompassModule's view direction and
//   the compass's icons (HUDCompassIconData, each with its HUDCompassIconViewModel: Distance, Angle,
//   Height and the controller's icon type) and its cardinal points; HUDDiscoveryModeTourTracker's
//   view model (the tour's title id, its stations, whether a tour is active). Copied in the modules'
//   own update calls (vtable slots), nothing written.
// - What it hides: the game's compass and tour panel, cut out of the game's UI layer at the UI
//   composite (the layer the composite samples is swapped for a copy with those rectangles cleared),
//   after every draw has been classified, so the screen detector still sees the compass.
// - What it sends: the HUD's touch targets as items `hud.<serial>.<key>`, and, while it isn't drawn
//   in explore, the context word `hud_game`: the layout's `explore-tools` layer (the phone's own
//   Map, Tours, Ikaros, Photo mode, Torch and Meditate buttons) keys on it.
//
// Desktop play (no viewport), a phone without items and [touch] hud=game keep the game's HUD. Lab
// verb `hud`.
void hud_init();                        // DllMain, after station_init: its context filter runs last
void hud_on_present(IDXGISwapChain* sc);  // Present
// The UI composite (ShaderClass::UIComposite): while the HUD is drawn, the game's UI layer (PS t85) is
// replaced for this draw by a copy without the compass and tour panel. false: nothing replaced; end
// puts the game's view back and releases *saved.
bool hud_ui_begin(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView** saved);
void hud_ui_end(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* saved);

}  // namespace aco
