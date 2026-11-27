#pragma once

struct IDXGISwapChain;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace aco {

// Odyssey's dialogue and cinematics in a portrait window (`[touch] dialog_portrait=pan`;
// docs/PORTS.md, "Dialogue in portrait").
//
// Odyssey keeps the vertical field of view, so a portrait window shows a window-wide slice of the
// 16:9 shot, and the game then covers all but a 16:9 band across its middle with cinematic bars.
// While the context is `dialog` (conversations, station narration, other cinematics) and the window
// is portrait, Aegis shows the game a 16:9 window instead (core/vswap.h: no real resize; the game
// renders the whole shot, framed and culled as in landscape, without bars) and presents a
// window-shaped crop of it, scaled to the window. The crop is framed on the shot's subject (what the
// depth of field focuses on; else its centre; at once after a camera cut) and follows the phone's
// drag 1:1 (`dlg.pan`, a gesture stream: Press, Values with the centroid, Release; layout revision
// 14's dialog layer). Frame Generation pauses meanwhile (core/vswap.h).
// Off while stereo runs. Lab verb `pan`.
void dialog_pan_init();                          // DllMain, after quiver_init
void dialog_pan_on_present(IDXGISwapChain* sc);  // Present, before the overlays draw
bool dialog_pan_active();                        // the pan wants the 16:9 frame this frame
// A depth-of-field draw (ShaderClass::Dof, any context): its DOFCommon constants, while the pan runs.
void dialog_pan_note_dof(ID3D11DeviceContext* ctx);
// The UI composite (ShaderClass::UIComposite, any context): while the slice is panned, the game's
// UI layer (UICompositingParameters_texture0, PS t85) is replaced for this draw by a copy moved
// sideways by the slice's offset from the frame's centre, so screen-anchored cinematic text (a
// station's title) stays centred in the slice, with the game's own look and fades. For a cinematic
// (not Aegis's menu screens), the layer's top quarter also moves down by the phone's top safe inset
// plus a small margin, so a title at the top clears the camera cutout; the rest stays, clear of the
// home indicator. begin returns false when nothing is moved; end puts the game's view back (and
// releases *saved).
bool dialog_pan_ui_begin(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView** saved);
void dialog_pan_ui_end(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* saved);

}  // namespace aco
