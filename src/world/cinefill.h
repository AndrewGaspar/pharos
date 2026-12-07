#pragma once
#include <d3d11.h>

namespace aco {

// Cinematics without bars ([display] cinematic_bars=fill; docs/PORTS.md, "Cinematics and the HUD on
// a wide or tall screen").
//
// Odyssey frames conversations, station narration and cutscenes 16:9. Its camera keeps the shot's
// vertical field of view at any window shape and renders the whole window (live: 32:9, r86; portrait,
// docs/PORTS.md "Dialogue in portrait"), and the bars are drawn on top: solid quads of the DirectDisplay pixel shader, in screen space (w = 1), covering exactly
// what lies outside the centred 16:9 box. They are drawn into the HDR scene before the temporal
// resolve and again into the back buffer after the UI composite. The game's own UI for the shot
// (subtitles, choices, titles) is laid out in that box (its UI draws use the box as viewport).
//
// With fill, Aegis binds a geometry shader to the game's DirectDisplay draws that drops every
// screen-space triangle lying wholly outside the centred 16:9 box of the draw's viewport. The bars
// go; anything that reaches into the box (a full-screen fade, a flash) is drawn as before. The scene
// under the bars is the game's own render of the same camera, so the box shows the shot as before and
// the sides of a wider window show more of the scene. In a narrower one (16:10) the box was a crop of
// that render: fill shows the shot's whole height, about 90% of the designed 16:9 width (the box's). A menu over a
// cinematic (the pause menu dims only the box) keeps the bars. Portrait is left to dialog_pan.h.
//
// [display] ui_area=16:9 keeps the game's HUD in the centred 16:9 box of a wider window with the
// game's own setting for it (ACOdyssey.ini [Options] WideAspectStretchedHUDMode=0, which has no row
// on the Options page): Aegis writes the key at DLL attach, before the game reads it.

// At DLL attach: the lab verb, and [display] ui_area into the game's ini before the game reads it.
void cinefill_init();
void cinefill_on_present(IDXGISwapChain* sc);
// A DirectDisplay draw (ShaderClass::DirectDisplay): binds the culling geometry shader; true when
// the caller must call cinefill_draw_end after issuing the draw.
struct CinefillSave {
  ID3D11GeometryShader* gs = nullptr;
  ID3D11ClassInstance* inst[8]{};
  UINT n_inst = 8;
  ID3D11Buffer* cb[2]{};
  ID3D11ShaderResourceView* srv = nullptr;
  ID3D11Query* query = nullptr;  // pipeline statistics around the draw (ours)
};
bool cinefill_draw_begin(ID3D11DeviceContext* ctx, CinefillSave* save);
void cinefill_draw_end(ID3D11DeviceContext* ctx, CinefillSave* save);
// The UI composite draw: keeps the game's UI layer (its t85) for the back buffer's bars, which look
// at it to tell a menu over a cinematic (it dims the whole 16:9 box: the bars stay) from the shot's
// own UI (subtitles, choices: the box's edges stay clear).
void cinefill_note_composite(ID3D11DeviceContext* ctx);
// A UI layer draw: notes whether the game laid its UI out in its 16:9 cinematic box.
void cinefill_note_ui(ID3D11DeviceContext* ctx);
// Aegis removed the game's bars in one of the last few frames (a cinematic): for the tap guard
// (world/walk_to.cpp), which otherwise finds the bars by their black edges.
bool cinefill_bars_recent();

}  // namespace aco
